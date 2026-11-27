find_package(ZLIB REQUIRED)

add_executable(TrmnlCoverCodecTest
  TrmnlCoverCodecTest.cpp
  ${REPO_ROOT}/src/network/TrmnlCoverCodec.cpp
  ${REPO_ROOT}/lib/miniz/src/InflateStream.cpp
  ${REPO_ROOT}/lib/miniz/src/miniz_impl.c
  ${REPO_ROOT}/lib/Memory/BuildScratch.cpp
  ${REPO_ROOT}/lib/hal/HalMemory.cpp
)
target_include_directories(TrmnlCoverCodecTest PRIVATE
  ${REPO_ROOT}/test/inflate_stream/stubs
  ${REPO_ROOT}/src/network
  ${REPO_ROOT}/lib/Memory
  ${REPO_ROOT}/lib/hal
  ${REPO_ROOT}/lib/miniz/src
)
target_link_libraries(TrmnlCoverCodecTest PRIVATE crosspoint_test_common ZLIB::ZLIB GTest::gtest_main)
gtest_discover_tests(TrmnlCoverCodecTest)
