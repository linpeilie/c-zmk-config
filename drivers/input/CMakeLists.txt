zephyr_library_amend()

zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)
zephyr_library_sources(iqs5xx.c)
zephyr_library_sources_ifdef(CONFIG_FUTABA_CONSOLE futaba_console.c)
