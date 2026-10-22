#pragma once

#include <filesystem>
#include <string>
#include <system_error>

// Output directory for test executables that write files. An explicit
// directory (the optional command-line argument) is returned unchanged.
// Without one, a per-test directory under the system temp directory is
// created and returned, so a bare run never litters the current directory.
inline std::string resolveTestOutputDirectory(const char *explicitDirectory,
                                              const char *testName) {
  if (explicitDirectory != nullptr) {
    return explicitDirectory;
  }
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / (std::string("ceyx_") + testName);
  std::error_code errorCode;
  std::filesystem::create_directories(directory, errorCode);
  return directory.string();
}
