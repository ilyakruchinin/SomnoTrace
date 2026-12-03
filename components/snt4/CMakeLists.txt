# SomnoTrace - SNTv4 compressed streaming container component

set(_snt4_reqs esp_rom json freertos)

idf_component_register(
    SRCS "snt4_codec.c" "snt4_gzip.c" "snt4_writer.c" "snt4_reader.c"
    INCLUDE_DIRS "include"
    REQUIRES ${_snt4_reqs}
)

if(SOMNOTRACE_STACK_AUDIT)
    target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage -Wframe-larger-than=3072)
endif()
