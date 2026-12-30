# SPDX-License-Identifier: Apache-2.0
set(_mgls_root "${CMAKE_CURRENT_LIST_DIR}/../../../muse_ai/sdk/xplat/mg_link_setup")
set(_mgls_proto "${CMAKE_CURRENT_LIST_DIR}/../../../muse_ai/sdk/protocols")

idf_component_register(
    SRCS
        "${_mgls_root}/src/mg_link_setup.c"
        "${_mgls_root}/src/mgls_util.c"
        "${_mgls_root}/src/mg_token_proof.c"
        "${_mgls_root}/src/crypto/mgls_crypto_psa.c"
    INCLUDE_DIRS
        "${_mgls_root}/include"
        "${_mgls_proto}"
    PRIV_INCLUDE_DIRS
        "${_mgls_root}/src"
        "${_mgls_root}/src/crypto"
    REQUIRES mbedtls
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE MGLS_CRYPTO_PSA=1)
set_source_files_properties("${_mgls_root}/src/crypto/mgls_crypto_psa.c"
    PROPERTIES COMPILE_DEFINITIONS
    "mglsc_ct_equal=mgls_psa_dup_ct_equal;mglsc_hmac_sha256=mgls_psa_dup_hmac_sha256"
)
