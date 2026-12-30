#ifndef HAMMURABI_TESTS_SUPPORT_TEMP_DIR_H
#define HAMMURABI_TESTS_SUPPORT_TEMP_DIR_H

#include <stdlib.h> // mkdtemp on Linux // NOLINT(modernize-deprecated-headers): POSIX, not in <cstdlib>
#include <unistd.h> // mkdtemp on macOS

#include <cerrno>
#include <filesystem>
#include <string>
#include <system_error>

namespace hammurabi::testing {

// A fresh, empty directory for one test, removed with everything in it when the test ends.
class temp_dir {
public:
    temp_dir() {
        auto pattern = (std::filesystem::temp_directory_path() / "hammurabi-test-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) { // creates a unique name atomically
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        }
        path_ = pattern;
    }
    temp_dir(const temp_dir&) = delete;
    temp_dir& operator=(const temp_dir&) = delete;
    temp_dir(temp_dir&&) = delete;
    temp_dir& operator=(temp_dir&&) = delete;
    ~temp_dir() {
        std::error_code ignored; // a destructor must not throw
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace hammurabi::testing

#endif // HAMMURABI_TESTS_SUPPORT_TEMP_DIR_H
