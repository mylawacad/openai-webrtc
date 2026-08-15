# atv_proto.h is part of the public API: atv_remote.h includes it, and callers
# use ATV_KEY_* / ATV_DIR_SHORT. It therefore lives in include/, not src/ --
# PRIV_INCLUDE_DIRS is not propagated to consumers.
#
# mbedtls and lwip are both PRIVATE: they appear only in the .c files, never in
# a public header, so consumers must not inherit them.
idf_component_register(SRCS "src/atv_remote.c" "src/atv_proto.c"
                            "src/atv_tls.c" "src/atv_polo.c" "src/atv_pair.c"
                            "src/cast_proto.c" "src/cast_client.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES mbedtls lwip esp_timer json)
