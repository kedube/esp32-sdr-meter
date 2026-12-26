idf_component_register(SRCS "src/amr_decoder.c" INCLUDE_DIRS "include")
# The envelope loop runs for every ADC sample.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
