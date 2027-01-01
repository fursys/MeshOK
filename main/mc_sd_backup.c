#include "mc_sd_backup.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "mc_sd_backup";
#define SRC_ROOT "/sdcard/meshcore"
#define DST_ROOT "/sdcard/meshcore_stage0_backup"
#define MARKER_FILE DST_ROOT "/BACKUP_OK"
#define MANIFEST_TMP DST_ROOT "/MANIFEST.tmp"
#define MANIFEST_FILE DST_ROOT "/MANIFEST.txt"

static uint32_t fnv1a32(uint32_t h, const uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        h ^= buf[i];
        h *= 16777619u;
    }
    return h;
}

static int copy_file_verified(const char *rel, uint64_t *total_bytes, FILE *mf)
{
    char src[256], dst[256];
    snprintf(src, sizeof(src), "%s/%s", SRC_ROOT, rel);
    snprintf(dst, sizeof(dst), "%s/%s", DST_ROOT, rel);

    FILE *in = fopen(src, "rb");
    if (!in) {
        ESP_LOGW(TAG, "skip missing %s (errno=%d)", src, errno);
        return 0;
    }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        ESP_LOGE(TAG, "open dst failed %s (errno=%d)", dst, errno);
        fclose(in);
        return -1;
    }

    uint8_t buf[512];
    uint32_t crc_src = 2166136261u, crc_dst = 2166136261u;
    uint64_t bytes = 0;
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        crc_src = fnv1a32(crc_src, buf, n);
        if (fwrite(buf, 1, n, out) != n) { rc = -1; break; }
        bytes += n;
    }
    if (ferror(in) || fflush(out) != 0 || fclose(out) != 0) rc = -1;
    out = NULL;
    fclose(in);
    if (rc != 0) {
        ESP_LOGE(TAG, "write copy failed %s", dst);
        return -1;
    }

    FILE *chk = fopen(dst, "rb");
    if (!chk) return -1;
    while ((n = fread(buf, 1, sizeof(buf), chk)) > 0) {
        crc_dst = fnv1a32(crc_dst, buf, n);
    }
    fclose(chk);
    if (crc_src != crc_dst) {
        ESP_LOGE(TAG, "checksum mismatch for %s (%08x != %08x)", rel, crc_src, crc_dst);
        return -1;
    }

    *total_bytes += bytes;
    fprintf(mf, "%s size=%llu fnv1a32=%08x\n", rel, (unsigned long long)bytes, crc_src);
    return 1;
}

static int copy_subdir_files(const char *sub, uint64_t *total_bytes, FILE *mf, int *count)
{
    char dpath[160];
    snprintf(dpath, sizeof(dpath), "%s/%s", SRC_ROOT, sub);
    DIR *d = opendir(dpath);
    if (!d) {
        if (strcmp(sub, "") == 0) return -1;
        return 0; /* chat/ или chan/ может отсутствовать на пустой карте */
    }

    int rcsum = 0;
    char mkdir_cmd[256];
    snprintf(mkdir_cmd, sizeof(mkdir_cmd), "%s/%s", DST_ROOT, sub);
    if (sub[0]) mkdir(mkdir_cmd, 0775);

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char rel[160];
        snprintf(rel, sizeof(rel), "%s%s%s", sub, sub[0] ? "/" : "", ent->d_name);
        char full[256];
        snprintf(full, sizeof(full), "%s/%s", SRC_ROOT, rel);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        /* В корне копируем только .bin файлы; во вложенных chat/chan — все обычные файлы */
        if (!sub[0] && !strstr(ent->d_name, ".bin")) continue;
        int r = copy_file_verified(rel, total_bytes, mf);
        if (r < 0) rcsum = -1;
        else if (r > 0) (*count)++;
    }
    closedir(d);
    return rcsum;
}

int mc_sd_stage0_backup_once(void)
{
    struct stat st;
    if (stat(MARKER_FILE, &st) == 0) {
        char info[128] = {0};
        FILE *bf = fopen(MARKER_FILE, "r");
        if (bf) { if (!fgets(info, sizeof(info), bf)) info[0] = '\0'; fclose(bf); }
        info[strcspn(info, "\r\n")] = '\0';
        ESP_LOGI(TAG, "SD-STAGE0-BACKUP already exists (%s), skip (manifest MANIFEST.txt on SD)", info);
        return 0;
    }

    mkdir(DST_ROOT, 0775);
    FILE *mf = fopen(MANIFEST_TMP, "w");
    if (!mf) {
        ESP_LOGE(TAG, "cannot create manifest (errno=%d)", errno);
        return -1;
    }

    uint64_t total_bytes = 0;
    int file_count = 0;
    int rc1 = copy_subdir_files("", &total_bytes, mf, &file_count);
    int rc2 = copy_subdir_files("chat", &total_bytes, mf, &file_count);
    int rc3 = copy_subdir_files("chan", &total_bytes, mf, &file_count);

    int rc = fclose(mf);
    if (rc1 != 0 || rc2 != 0 || rc3 != 0 || rc != 0) {
        ESP_LOGE(TAG, "SD-STAGE0-BACKUP FAILED rc=%d/%d/%d fclose=%d", rc1, rc2, rc3, rc);
        return -2;
    }

    if (rename(MANIFEST_TMP, MANIFEST_FILE) != 0) {
        ESP_LOGE(TAG, "rename manifest failed errno=%d", errno);
        return -3;
    }
    FILE *ok = fopen(MARKER_FILE ".tmp", "w");
    if (!ok) return -4;
    fprintf(ok, "files=%d bytes=%llu\n", file_count, (unsigned long long)total_bytes);
    fclose(ok);
    if (rename(MARKER_FILE ".tmp", MARKER_FILE) != 0) {
        ESP_LOGE(TAG, "rename BACKUP_OK failed errno=%d", errno);
        return -5;
    }

    ESP_LOGI(TAG, "SD-STAGE0-BACKUP OK files=%d bytes=%llu dst=%s (checksums verified, main_hwm=%u words)",
             file_count, (unsigned long long)total_bytes, DST_ROOT, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return 0;
}
