cmake_minimum_required(VERSION 3.16)
project(crosspoint_reader_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Pinned to the same version platformio.ini's [env:default]/[env:sticky]/[env:slim]
# lib_deps use (bblanchon/ArduinoJson @ 7.4.2) so host tests exercise identical
# trimming/serialization behavior to the firmware build.
FetchContent_Declare(
  ArduinoJson
  GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
  GIT_TAG v7.4.2
)
set(ARDUINOJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ArduinoJson)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_library(crosspoint_test_common INTERFACE)
target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}
  ${REPO_ROOT}/lib
)
target_compile_options(crosspoint_test_common INTERFACE
  -Wall
  -Wextra
  -pedantic
)

enable_testing()
include(GoogleTest)

add_subdirectory(streaming_json_parser)
add_subdirectory(release_json_parser)
add_subdirectory(differential_rounding)
add_subdirectory(hyphenation_eval)
add_subdirectory(utf8_compose)
add_subdirectory(arabic_shaper)
add_subdirectory(midad_app_settings_load_plan)
add_subdirectory(ota_rollback_recovery_plan)
add_subdirectory(ota_rollback_digest_format)
add_subdirectory(foulad_opds_hooks_pure)
add_subdirectory(opds_filename)
add_subdirectory(url_utils)
add_subdirectory(opds_feed_error)
add_subdirectory(html_to_plain_text)
add_subdirectory(library_text)
add_subdirectory(library_format)
add_subdirectory(library_index_file)
add_subdirectory(library_builder)
# Upstream's minibidi_arabic test is deliberately not carried: it asserts that
# BidiUtils emits Arabic presentation forms, but this fork shapes at draw time in
# lib/ArabicShaper (see test/arabic_shaper, which covers the same forms).
add_subdirectory(combining_marks)
add_subdirectory(ligature_guard)
add_subdirectory(builtin_font_kerning)
add_subdirectory(credential_integrity)
add_subdirectory(http_verified_fetch)
add_subdirectory(xml_parser_utils)
add_subdirectory(token_boundary)
add_subdirectory(ble_device_info_payload)
add_subdirectory(x4pro_power_button_gesture)
add_subdirectory(http_url_origin)
add_subdirectory(apps_grid_layout)
add_subdirectory(foulad_core_endpoints)
add_subdirectory(x3_memory_budget)
add_subdirectory(core_ca_anchors)
add_subdirectory(http_url_parts)
add_subdirectory(void_element_normalizer)
add_subdirectory(wifi_connect_policy)
add_subdirectory(opds_cover_cache_path)
add_subdirectory(koreader_xpath_resolver)
add_subdirectory(koreader_server_origin)
add_subdirectory(ota_test_repo_guard)
add_subdirectory(progress_comparison)
add_subdirectory(font_cache_manager)
add_subdirectory(css_parser)
# Upstream suite, disabled in this fork: its GfxRenderer stub models upstream's
# renderer, which has no kashida/Arabic-font API (getKashidaGlyphWidth,
# wordHasKashidaPoint, getArabicFontIdFor, ArabicTextMarkers). Re-enable by
# extending test/chapter_html_slim_parser/stubs to cover them. This fork's own
# parser coverage lives in test/void_element_normalizer.
# add_subdirectory(chapter_html_slim_parser)
add_subdirectory(korean_line_breaking)
add_subdirectory(em_dash_line_breaking)
add_subdirectory(keyboard_layout_set)
add_subdirectory(reading_heatmap_layout)
add_subdirectory(keyboard_extension)
add_subdirectory(stats_list_layout)
add_subdirectory(page_link)
add_subdirectory(css_section_cache)
add_subdirectory(settings_extension)
add_subdirectory(settings_enum_labels)
add_subdirectory(firmware_update_policy)
add_subdirectory(opds_browser_layout)
add_subdirectory(ota_ca_anchors)
add_subdirectory(cover_thumbs)
add_subdirectory(settings_category_grid)
add_subdirectory(content_opf_parser)
add_subdirectory(chapter_position)
add_subdirectory(book_metadata_cache)
add_subdirectory(home_button)
add_subdirectory(button_press_navigation)

add_subdirectory(inflate_stream)
add_subdirectory(inflate_reader)
add_subdirectory(zip_file)
add_subdirectory(fs_helpers)
add_subdirectory(http_header)
add_subdirectory(txt_to_html)

add_subdirectory(absolute_grayscale)

add_subdirectory(gif_support)

add_subdirectory(bmp_to_bmp)

add_subdirectory(sd_card_font)
add_subdirectory(sd_font_registry)
add_subdirectory(clipping_preview)
add_subdirectory(glyph_bitmap)

add_subdirectory(clipping_store)
add_subdirectory(reader_session)
add_subdirectory(plugin_catalog_paging)
add_subdirectory(plugin_manifest_classification)
add_subdirectory(plugin_picker_layout)
add_subdirectory(protected_paths)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME translation_spacing COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_translation_spacing.py)
add_test(NAME TrustedTimeTimezone COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_trusted_time.py)
add_test(NAME RemoteButtonInputIntegration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_remote_button_input.py)
add_test(NAME confirmation_translations COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_confirmation_translations.py)
add_test(NAME BleLearning COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_ble_learning.py)
add_subdirectory(ble_link_note_title)
add_subdirectory(ble_chapter_build_gate)
add_subdirectory(ble_remote_turn_gate)

add_subdirectory(${REPO_ROOT}/lib/BlePageTurner/test BlePageTurnerTests)

add_test(NAME selection_buttons COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_selection_buttons.py)
add_test(NAME list_viewport COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_list_viewport.py)
add_test(NAME clipping_highlight_planes COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_clipping_highlight_planes.py)
add_test(NAME clipping_selection_text COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_clipping_selection_text.py)

# Upstream's recursive_dictionary test is deliberately not run: it compiles
# upstream's DictionaryDefinitionActivity internals, while this fork keeps its
# own DictionaryStore-based definition screen.
# add_test(NAME recursive_dictionary COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_recursive_dictionary.py)
