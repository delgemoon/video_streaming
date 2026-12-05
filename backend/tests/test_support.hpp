#pragma once

#include "core/util.hpp"

#include <boost/test/unit_test.hpp>
#include <filesystem>

namespace vsp::test {

struct TempDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() / ("vsp-test-" + util::generate_id());
    TempDirectory() { std::filesystem::create_directory(path); }
    ~TempDirectory() { std::filesystem::remove_all(path); }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
};

} // namespace vsp::test
