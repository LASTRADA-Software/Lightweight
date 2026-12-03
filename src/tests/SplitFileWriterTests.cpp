// SPDX-License-Identifier: Apache-2.0
//
// SplitFileWriter (tools_shared, the code generator's file splitting): moved here from MigrationTests.cpp, so that
// the tools-only cases sit in a TU of their own, built with the tools (ODBC only).

#include <catch2/catch_test_macros.hpp>

#include <vector>

#include <CodeGen/SplitFileWriter.hpp>

TEST_CASE("SplitFileWriter: bin-packs blocks within budget", "[CodeGen][SplitFileWriter]")
{
    using namespace Lightweight::CodeGen;

    std::vector<CodeBlock> blocks {
        { .content = "A\n", .lineCount = 1 },
        { .content = "B\nB\n", .lineCount = 2 },
        { .content = "C\n", .lineCount = 1 },
        { .content = "D\nD\nD\n", .lineCount = 3 },
    };
    auto const chunks = GroupBlocksByLineBudget(blocks, 3);
    REQUIRE(chunks.size() >= 2);
    for (auto const& chunk: chunks)
        CHECK_FALSE(chunk.empty());
}

TEST_CASE("SplitFileWriter: emits single chunk when total fits", "[CodeGen][SplitFileWriter]")
{
    using namespace Lightweight::CodeGen;
    std::vector<CodeBlock> blocks {
        { .content = "A\n", .lineCount = 1 },
        { .content = "B\n", .lineCount = 1 },
    };
    auto const chunks = GroupBlocksByLineBudget(blocks, 100);
    REQUIRE(chunks.size() == 1);
    CHECK(chunks[0].size() == 2);
}

TEST_CASE("SplitFileWriter: maxLinesPerFile=0 keeps everything in one chunk", "[CodeGen][SplitFileWriter]")
{
    using namespace Lightweight::CodeGen;
    std::vector<CodeBlock> blocks {
        { .content = "x\n", .lineCount = 1 },
        { .content = "y\n", .lineCount = 1 },
        { .content = "z\n", .lineCount = 1 },
    };
    auto const chunks = GroupBlocksByLineBudget(blocks, 0);
    REQUIRE(chunks.size() == 1);
    CHECK(chunks[0].size() == 3);
}

TEST_CASE("SplitFileWriter: oversize block lands wholly in its own chunk", "[CodeGen][SplitFileWriter]")
{
    using namespace Lightweight::CodeGen;
    std::vector<CodeBlock> blocks {
        { .content = "small\n", .lineCount = 1 },
        { .content = "huge\nhuge\nhuge\nhuge\nhuge\nhuge\nhuge\nhuge\nhuge\n", .lineCount = 9 },
        { .content = "tail\n", .lineCount = 1 },
    };
    auto const chunks = GroupBlocksByLineBudget(blocks, 3);
    // Since the huge block exceeds the budget but cannot be split, it must occupy
    // its own chunk while small/tail can be elsewhere.
    REQUIRE(chunks.size() >= 2);
    bool foundSoloHuge = false;
    for (auto const& chunk: chunks)
        if (chunk.size() == 1 && chunk[0].lineCount == 9)
            foundSoloHuge = true;
    CHECK(foundSoloHuge);
}
