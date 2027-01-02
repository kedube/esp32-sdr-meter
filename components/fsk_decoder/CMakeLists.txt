idf_component_register(SRCS "src/fsk.c" "src/orion.c" "src/orion_iq.c" "src/wmbus_radio.c" INCLUDE_DIRS "include")
# The front end runs for every ADC sample.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
