# Copyright (c) 2026 Bernhard Haumacher
#
# The ESP-IDF project. Each target builds in its own directory:
#   idf.py -B build-esp32c6 set-target esp32c6 && idf.py -B build-esp32c6 build
# The OTA updater is a separate project in updater/ (doc/ota.md); build it into the directory of
# the same name there (updater/build-esp32c6) to get a complete flash_args.

cmake_minimum_required(VERSION 3.16)

# Keep the generated sdkconfig inside the build directory, so that build-esp32c6 and
# build-esp32s3 do not overwrite each other's configuration. Settings belong in sdkconfig.defaults.
set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")

# Flash size, partition table and app version (shared with the updater).
include("${CMAKE_CURRENT_LIST_DIR}/hc_project.cmake")
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults" "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.app")
hc_add_flash_defaults()
hc_add_extra_ca_defaults()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# The managed components (main/idf_component.yml) are pinned per target: the component manager
# records the target in its lock file and would rewrite a shared one on every target switch.
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_CURRENT_LIST_DIR}/dependencies.lock.${IDF_TARGET}")

# A socket is writable for select() while one segment still fits its send buffer (lwIP's default:
# while the buffer is nearly empty). With the send buffer of two segments (sdkconfig.defaults.app,
# homecontrol #74) lwIP's default TCP_SNDLOWAT is the buffer less one byte: after any write the
# socket stays unwritable until everything sent is acknowledged, and the TLS transport, which waits
# for writability before each write, sends one TLS record per round trip. The WebSocket library writes
# a frame as two records (header, payload): every message to E-Home took two round trips, each with
# the server's delayed acknowledgement (haumacher/ehome #246, measured 80-100 ms per message on the
# LAN). The memory bound stays the send buffer; this only lets select() report room that is there.
idf_build_set_property(COMPILE_DEFINITIONS "TCP_SNDLOWAT=TCP_MSS" APPEND)

project(homecontrol)

hc_check_partition_table()
hc_check_extra_ca()

# ---- The OTA layout in the flash targets ------------------------------------------------------
#
# The IDF flashes an app to the "default boot partition", which is the factory partition when there
# is one - here the updater. The application belongs in ota_0: rewrite the entries of `flash` and
# `app-flash` (and so flash_args, app-flash_args and flasher_args.json). `flash` also writes an
# otadata image that selects ota_0 (instead of a blank one, which would boot the updater first) and
# the updater from the updater's build directory of the same name.

partition_table_get_partition_info(hc_factory_offset "--partition-type app --partition-subtype factory" "offset")
partition_table_get_partition_info(hc_ota0_offset "--partition-type app --partition-subtype ota_0" "offset")
partition_table_get_partition_info(hc_otadata_offset "--partition-type data --partition-subtype ota" "offset")
partition_table_get_partition_info(hc_otadata_size "--partition-type data --partition-subtype ota" "size")
if(NOT hc_factory_offset OR NOT hc_ota0_offset OR NOT hc_otadata_offset)
	message(FATAL_ERROR "${HC_PARTITION_CSV} lacks the updater (factory), ota_0 or otadata partition")
endif()

idf_build_get_property(hc_python PYTHON)
set(hc_otadata_bin "${CMAKE_BINARY_DIR}/ota_data_ota0.bin")
add_custom_command(OUTPUT "${hc_otadata_bin}"
	COMMAND ${hc_python} "${HC_ESP_DIR}/tools/gen_otadata.py" ${hc_otadata_size} "${hc_otadata_bin}"
	DEPENDS "${HC_ESP_DIR}/tools/gen_otadata.py" "${HC_PARTITION_CSV}"
	VERBATIM)
add_custom_target(hc_otadata ALL DEPENDS "${hc_otadata_bin}")
add_dependencies(flash hc_otadata)

# The updater's build directory has the same name as this one (build-esp32c6 <-> updater/build-esp32c6).
get_filename_component(hc_build_name "${CMAKE_BINARY_DIR}" NAME)
set(hc_updater_bin "${HC_ESP_DIR}/updater/${hc_build_name}/hc_updater.bin")
file(RELATIVE_PATH hc_updater_bin_rel "${CMAKE_BINARY_DIR}" "${hc_updater_bin}")
if(NOT EXISTS "${hc_updater_bin}")
	message(STATUS "OTA updater not built yet (${hc_updater_bin}): flash_args will name it; build it with "
		"'idf.py -B ${hc_build_name} build' in platform/esp/updater (same HC_FLASH_SIZE) before flashing")
endif()

# Rewrites one flash target: the image at the factory offset (the application; the IDF names it with
# a generator expression) moves to ota_0, the blank otadata becomes ours, and (for `flash`) the
# updater goes to the factory offset.
function(hc_rewrite_flash_target target with_extras)
	get_target_property(images ${target} IMAGES)
	get_target_property(files ${target} FLASH_FILE)
	get_target_property(entries ${target} FLASH_ENTRY)
	set(moved FALSE)
	set(new_images)
	foreach(image IN LISTS images)
		if(image MATCHES "^${hc_factory_offset} (.*)$")
			set(image "${hc_ota0_offset} ${CMAKE_MATCH_1}")
			set(moved TRUE)
		elseif(with_extras AND image STREQUAL "${hc_otadata_offset} ota_data_initial.bin")
			set(image "${hc_otadata_offset} ota_data_ota0.bin")
		endif()
		list(APPEND new_images "${image}")
	endforeach()
	if(NOT moved)
		message(FATAL_ERROR "flash target ${target} has no image at ${hc_factory_offset} to move to ota_0 (IDF changed?)")
	endif()
	list(TRANSFORM files REPLACE "^\"${hc_factory_offset}\" : " "\"${hc_ota0_offset}\" : ")
	list(TRANSFORM entries REPLACE "\"offset\" : \"${hc_factory_offset}\"" "\"offset\" : \"${hc_ota0_offset}\"")
	if(with_extras)
		list(TRANSFORM files REPLACE "\"ota_data_initial.bin\"$" "\"ota_data_ota0.bin\"")
		list(TRANSFORM entries REPLACE "\"file\" : \"ota_data_initial.bin\"" "\"file\" : \"ota_data_ota0.bin\"")
		list(APPEND new_images "${hc_factory_offset} ${hc_updater_bin_rel}")
		list(APPEND files "\"${hc_factory_offset}\" : \"${hc_updater_bin_rel}\"")
		list(APPEND entries "\"updater\" : { \"offset\" : \"${hc_factory_offset}\", \"file\" : \"${hc_updater_bin_rel}\", \"encrypted\" : \"false\" }")
	endif()
	set_target_properties(${target} PROPERTIES IMAGES "${new_images}" FLASH_FILE "${files}" FLASH_ENTRY "${entries}")
endfunction()

# ---- The storage partition's image (doc/persistence.md) ------------------------------------
#
# storage.bin is an empty LittleFS image of the storage partition, so that a device flashed over
# USB (or with the web flasher) mounts it; the device never formats it itself. The web UI is not
# in it: it is compiled into the firmware (components/hc_web, tools/gen_ui_files.py) and updated
# with it over the air. littlefs_create_partition_image comes with joltwallet/littlefs and installs
# littlefs-python into a venv in the build directory on first use.

set(hc_storage_stage "${CMAKE_BINARY_DIR}/storage_image")
file(MAKE_DIRECTORY "${hc_storage_stage}")
littlefs_create_partition_image(storage "${hc_storage_stage}" FLASH_IN_PROJECT)

# ---- The image slot (issue #87, spec/runtime-image.md 7) --------------------------------------
#
# The partition `image` must start erased: an erased slot is "no image", while old bytes there (on
# 4 MB the slot was part of the application partition before) would be checked as an image at boot
# and refused. A full flash writes one erased sector (4 KB of 0xFF, image-empty.bin) at its start:
# the magic is then FF FF FF FF. The rest of the slot is never read without a valid header.

partition_table_get_partition_info(hc_image_offset "--partition-name image" "offset")
if(NOT hc_image_offset)
	message(FATAL_ERROR "${HC_PARTITION_CSV} lacks the partition image (spec/runtime-image.md 7)")
endif()
set(hc_image_empty_bin "${CMAKE_BINARY_DIR}/image-empty.bin")
add_custom_command(OUTPUT "${hc_image_empty_bin}"
	COMMAND ${hc_python} -c "import sys; open(sys.argv[1], 'wb').write(bytes([255]) * 4096)" "${hc_image_empty_bin}"
	VERBATIM)
add_custom_target(hc_image_empty ALL DEPENDS "${hc_image_empty_bin}")
add_dependencies(flash hc_image_empty)
esptool_py_flash_target_image(flash image "${hc_image_offset}" "${hc_image_empty_bin}")

hc_rewrite_flash_target(flash TRUE)
hc_rewrite_flash_target(app-flash FALSE)

# The IDF checks an app against every app partition and only warns while one of them fits; the
# application must fit ota_0.
partition_table_add_check_size_target(hc_app_check_size
	DEPENDS gen_project_binary
	BINARY_PATH "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
	PARTITION_TYPE app PARTITION_SUBTYPE ota_0)
add_dependencies(app hc_app_check_size)
