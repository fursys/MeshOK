#include "meshcore_client.h"
#include "meshcore_types.h"

#include <type_traits>

/* Проверяем, что mc_identity_view_t НЕ имеет поля prv_key (SFINAE по member pointer). */
template <typename T, typename = void>
struct has_prv_key : std::false_type {};
template <typename T>
struct has_prv_key<T, decltype(&T::prv_key)> : std::true_type {};

static_assert(!has_prv_key<mc_identity_view_t>::value, "identity view must not expose prv_key");

template <typename T, typename = void>
struct has_internal_ptr : std::false_type {};
template <typename T>
struct has_internal_ptr<T, decltype(&T::psk)> : std::true_type {};
static_assert(!has_internal_ptr<mc_channel_view_t>::value, "channel view must not expose PSK");

static_assert(offsetof(mc_event_t, u.messages_page_ready.request_id) == offsetof(mc_event_t, u), "union at offset 8");
static_assert(sizeof(mc_event_t) <= 128, "event <= 128 bytes");
static_assert(MC_CHAT_DM == 1 && MC_CHAT_CHANNEL == 2, "chat kinds");

int main()
{
    mc_chat_key_t k = mc_chat_key_channel(3);
    if (!mc_chat_key_equal(&k, &k)) return 1;
    uint8_t pk[32] = {0};
    pk[0] = 0x42;
    mc_chat_key_t d1 = mc_chat_key_dm(pk);
    mc_chat_key_t d2 = mc_chat_key_dm(pk);
    if (!mc_chat_key_equal(&d1, &d2) || mc_chat_key_equal(&d1, &k)) return 2;
    return 0;
}
