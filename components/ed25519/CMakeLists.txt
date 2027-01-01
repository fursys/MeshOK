idf_component_register(
    SRCS
        "add_scalar.c"
        "fe.c"
        "ge.c"
        "key_exchange.c"
        "keypair.c"
        "sc.c"
        "sha512.c"
        "sign.c"
        "verify.c"
    # seed.c excluded: we use esp_fill_random() in meshcore_storage.c instead
    INCLUDE_DIRS "."
)
