#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

// The default binary may be rebuilt at a different entity width (lane step 1:
// 64/32). Two kinds of test cannot live in it:
//   * a test that drives one slot to Entity::VERSION_MASK (it cannot finish once
//     the version field is 32 bits wide), and
//   * a test that hand-stamps a pre-v7 header and loads it (the width gate refuses it).
// They belong in tests/Variant/Narrow and tests/Variant/Legacy, built at the width
// they need. This guard reads every other test source and fails if either shape
// reappears. A deliberate refusal test carries the marker `// width-gate-case`.

#ifndef ASTRA_TEST_SOURCE_DIR
    #error "ASTRA_TEST_SOURCE_DIR must be defined by the build (premake passes the repo's tests/ path)"
#endif

namespace
{
    constexpr const char* kMarker = "// width-gate-case";

    struct Hit
    {
        std::string file;
        std::size_t line;
        std::string text;
    };

    std::vector<std::filesystem::path> Sources()
    {
        namespace fs = std::filesystem;
        std::vector<fs::path> out;
        const fs::path root = fs::path(ASTRA_TEST_SOURCE_DIR);
        const fs::path variant = root / "Variant";
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(root))
        {
            if (!e.is_regular_file() || e.path().extension() != ".cpp") continue;
            const std::string rel = fs::relative(e.path(), variant).generic_string();
            if (rel.rfind("..", 0) != 0) continue;   // inside tests/Variant/
            out.push_back(e.path());
        }
        return out;
    }

    std::string Report(const std::vector<Hit>& hits)
    {
        std::string s;
        for (const Hit& h : hits)
            s += "\n  " + h.file + ":" + std::to_string(h.line) + ": " + h.text;
        return s;
    }
}

TEST(WidthVariantGuard, DefaultBinaryHasNoVersionMaskLoops)
{
    const std::regex loopRe(R"(<\s*(Astra::)?Entity::VERSION_MASK)");
    std::vector<Hit> hits;
    const auto sources = Sources();
    ASSERT_FALSE(sources.empty()) << "no test sources under " << ASTRA_TEST_SOURCE_DIR;
    for (const auto& path : sources)
    {
        std::ifstream in(path);
        std::string line;
        for (std::size_t n = 1; std::getline(in, line); ++n)
            if (std::regex_search(line, loopRe))
                hits.push_back({path.filename().string(), n, line});
    }
    EXPECT_TRUE(hits.empty())
        << "VERSION_MASK loops belong in tests/Variant/Narrow:" << Report(hits);
}

TEST(WidthVariantGuard, DefaultBinaryStampsNoPreV7HeaderUnlessMarked)
{
    const std::regex stampRe(R"(header\.version\s*=\s*[0-6]\b)");
    std::vector<Hit> hits;
    for (const auto& path : Sources())
    {
        std::ifstream in(path);
        std::string line;
        for (std::size_t n = 1; std::getline(in, line); ++n)
            if (std::regex_search(line, stampRe) && line.find(kMarker) == std::string::npos)
                hits.push_back({path.filename().string(), n, line});
    }
    EXPECT_TRUE(hits.empty())
        << "hand-stamped pre-v7 archives belong in tests/Variant/Legacy (or carry "
        << kMarker << "):" << Report(hits);
}
