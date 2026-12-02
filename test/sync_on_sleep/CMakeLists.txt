add_executable(SyncOnSleepTest
  SyncOnSleepTest.cpp
  ${REPO_ROOT}/src/sync/SyncOnSleep.cpp
)

# The stubs replace the SD card, the book, and the store; they come before the real headers.
target_include_directories(SyncOnSleepTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/src
  ${REPO_ROOT}/lib/KOReaderSync
)

# The test checks with assert(), which a Release build would remove.
target_compile_options(SyncOnSleepTest PRIVATE -UNDEBUG)

add_test(NAME SyncOnSleep COMMAND SyncOnSleepTest)
