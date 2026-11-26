add_executable(BuiltinFontKerningTest
  BuiltinFontKerningTest.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFont.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)

target_include_directories(BuiltinFontKerningTest PRIVATE
  ${REPO_ROOT}/lib/EpdFont
  ${REPO_ROOT}/lib/Utf8
)

# Generated font headers leave the trailing glyphMissHandler to zero-init.
target_compile_options(BuiltinFontKerningTest PRIVATE -Wno-missing-field-initializers)

target_link_libraries(BuiltinFontKerningTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(BuiltinFontKerningTest)
