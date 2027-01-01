#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "mc_vfs_fault.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

int main(void)
{
    char dir[] = "/tmp/mc_vfs_test_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[128];
    snprintf(path, sizeof(path), "%s/a.bin", dir);
    char path2[128];
    snprintf(path2, sizeof(path2), "%s/b.bin", dir);

    mc_vfs_fault_state_t st;
    mc_vfs_fault_init(&st, 0, 0);
    mc_vfs_ops_t ops = *mc_vfs_fault_ops();
    ops.ctx = &st;

    void *f = ops.open(ops.ctx, path, "wb");
    CHECK(f != NULL);
    CHECK(ops.write(ops.ctx, f, "hello", 5) == 5);
    CHECK(ops.fflush(ops.ctx, f) == 0);
    CHECK(ops.size(ops.ctx, f) == 5);
    CHECK(ops.close(ops.ctx, f) == 0);
    int64_t sz = -1;
    CHECK(ops.stat(ops.ctx, path, &sz) == 0 && sz == 5);
    CHECK(ops.rename(ops.ctx, path, path2) == 0);
    CHECK(ops.stat(ops.ctx, path, &sz) != 0);
    CHECK(ops.remove(ops.ctx, path2) == 0);

    /* Fault on N=3 write call */
    mc_vfs_fault_init(&st, MC_FAULT_WRITE, 3);
    ops.ctx = &st;
    f = ops.open(ops.ctx, path, "wb");
    CHECK(f != NULL);
    CHECK(ops.write(ops.ctx, f, "abc", 3) == 3);
    CHECK(ops.write(ops.ctx, f, "def", 3) == 3);
    CHECK(ops.write(ops.ctx, f, "ghi", 3) == -1); /* 3-й write падает */
    CHECK(ops.write(ops.ctx, f, "jkl", 3) == 3);  /* последующие работают */
    ops.close(ops.ctx, f);
    ops.stat(ops.ctx, path, &sz);
    CHECK(sz == 9);
    CHECK(st.injected == 1);

    /* Fault sweep: сбой ровно на каждой 1-й операции каждого типа изолированно */
    uint32_t masks[] = { MC_FAULT_OPEN, MC_FAULT_FFLUSH, MC_FAULT_CLOSE, MC_FAULT_RENAME };
    for (unsigned i = 0; i < sizeof(masks)/sizeof(masks[0]); i++) {
        mc_vfs_fault_init(&st, masks[i], 1);
        ops.ctx = &st;
        void *h = ops.open(ops.ctx, path, "wb");
        if (masks[i] == MC_FAULT_OPEN) {
            CHECK(h == NULL && st.injected == 1);
        } else {
            CHECK(h != NULL);
            if (masks[i] == MC_FAULT_FFLUSH) CHECK(ops.fflush(ops.ctx, h) == -1 && st.injected == 1);
            if (masks[i] == MC_FAULT_CLOSE) CHECK(ops.close(ops.ctx, h) == -1 && st.injected == 1);
            else ops.close(ops.ctx, h);
        }
    }
    ops.remove(ops.ctx, path);
    rmdir(dir);
    printf("PASS test_mc_vfs_fault\n");
    return 0;
}
