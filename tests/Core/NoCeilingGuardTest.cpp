#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

// There is no component-type ceiling. This guard reads every header and test source and
// fails when a name of the old ceiling, or of the id-indexed column array it sized, comes
// back. MAX_SPARSE_COMPONENTS is a different cap and does not contain the old name.

#ifndef ASTRA_TEST_SOURCE_DIR
    #error "ASTRA_TEST_SOURCE_DIR must be defined by the build (premake passes the repo's tests/ path)"
#endif

TEST(NoCeilingGuard, NoCeilingNamesLeft)
{
    namespace fs = std::filesystem;
    const fs::path tests = fs::path(ASTRA_TEST_SOURCE_DIR);
    const fs::path include = tests.parent_path() / "include";
    std::string hits;
    for (const fs::path& root : {tests, include})
    {
        std::size_t files = 0;
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(root))
        {
            const std::string ext = e.path().extension().string();
            if (!e.is_regular_file() || (ext != ".hpp" && ext != ".cpp")) continue;
            if (e.path().filename() == "NoCeilingGuardTest.cpp") continue;   // names them itself
            std::ifstream in(e.path());
            ASSERT_TRUE(in.is_open()) << e.path();
            ++files;
            std::string line;
            for (std::size_t n = 1; std::getline(in, line); ++n)
                for (const char* name : {"MAX_COMPONENTS", "idToColumn"})
                    if (line.find(name) != std::string::npos)
                        hits += "\n  " + e.path().generic_string() + ":" + std::to_string(n) + ": " + line;
        }
        ASSERT_GT(files, 0u) << "no sources under " << root;
    }
    EXPECT_TRUE(hits.empty()) << "names of the removed component ceiling:" << hits;
}
