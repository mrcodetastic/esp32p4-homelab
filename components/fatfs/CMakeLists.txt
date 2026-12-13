idf_build_get_property(target IDF_TARGET)

file(TO_CMAKE_PATH "$ENV{IDF_PATH}" IDF_PATH_CMAKE)
set(IDF_FATFS_DIR "${IDF_PATH_CMAKE}/components/fatfs")

set(srcs
    "${IDF_FATFS_DIR}/diskio/diskio.c"
    "${IDF_FATFS_DIR}/diskio/diskio_rawflash.c"
    "${IDF_FATFS_DIR}/diskio/diskio_wl.c"
    "${IDF_FATFS_DIR}/src/ff.c"
    "${IDF_FATFS_DIR}/src/ffunicode.c"
)

set(include_dirs
    "src"
    "${IDF_FATFS_DIR}/diskio"
    "${IDF_FATFS_DIR}/src"
)

set(requires "wear_levelling")

if(${target} STREQUAL "linux")
    list(APPEND srcs "${IDF_FATFS_DIR}/port/linux/ffsystem.c")
else()
    list(APPEND srcs
        "${IDF_FATFS_DIR}/port/freertos/ffsystem.c"
        "${IDF_FATFS_DIR}/diskio/diskio_sdmmc.c"
        "${IDF_FATFS_DIR}/vfs/vfs_fat.c"
        "${IDF_FATFS_DIR}/vfs/vfs_fat_sdmmc.c"
        "${IDF_FATFS_DIR}/vfs/vfs_fat_spiflash.c"
    )
    list(APPEND include_dirs "${IDF_FATFS_DIR}/vfs")
    list(APPEND requires "sdmmc" "esp_driver_sdmmc" "esp_driver_sdspi")
    list(APPEND priv_requires "vfs" "esp_driver_gpio")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS ${include_dirs}
    REQUIRES ${requires}
    PRIV_REQUIRES ${priv_requires}
)

# Force-include our exFAT-enabled ffconf.h before ESP-IDF's stock ffconf.h
# so fatfs and all dependent components (e.g. usb_host_msc, main) share the exact same FatFs ABI.
target_compile_options(${COMPONENT_LIB} PUBLIC
    "$<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-include;${CMAKE_CURRENT_LIST_DIR}/src/ffconf.h>"
)
