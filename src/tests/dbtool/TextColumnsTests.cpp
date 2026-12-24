// SPDX-License-Identifier: Apache-2.0

#include "../../tools/dbtool/TextColumns.hpp"

#include <catch2/catch_test_macros.hpp>

using Lightweight::Tools::CutToColumns;

// Finding 66 of the second bug review (#734): a line that wraps breaks the block it belongs to.
TEST_CASE("A line is cut to the columns of the terminal", "[dbtool][regression]")
{
    CHECK(CutToColumns("abcdef", 10) == "abcdef");
    CHECK(CutToColumns("abcdef", 6) == "abcdef");
    CHECK(CutToColumns("abcdef", 5) == "abcde");
    CHECK(CutToColumns("abc", 0).empty());
    CHECK(CutToColumns("", 5).empty());
}

TEST_CASE("Cutting a line splits no character and knows the wide ones", "[dbtool][regression]")
{
    CHECK(CutToColumns("äöü", 2) == "äö");
    CHECK(CutToColumns("漢字", 4) == "漢字");
    CHECK(CutToColumns("漢字", 3) == "漢");
    CHECK(CutToColumns("a😀b", 3) == "a😀");
    CHECK(CutToColumns("a😀b", 2) == "a");
    // A combining mark takes no column of its own.
    CHECK(CutToColumns("e\u0301x", 1) == "e\u0301");
    // Bytes that are no UTF-8 count one each.
    CHECK(CutToColumns("\xFF\xFEx", 2) == "\xFF\xFE");
    CHECK(CutToColumns("a\xE6", 5) == "a\xE6");
}
