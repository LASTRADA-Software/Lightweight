// SPDX-License-Identifier: Apache-2.0
//
// Guard for issue #728: a record carrying a `Lightweight::Description<>` must reach the DataMapper
// through its descriptor only, never through reflection-cpp's aggregate decomposition
// (`Reflection::ToTuple`, which `MemberIndexOf`, `CallOnMembers`, `MemberTypeOf` and `CountMembers`
// all build on). That decomposition is what makes wide records expensive to compile.
//
// The records below inherit one of their columns from a base class. They stay aggregates, so they
// satisfy DataMapperRecord, but a structured binding cannot decompose a class whose data members are
// split between it and a base, and every way reflection-cpp has of counting or reaching the members
// (`CountMembers`, `ToTuple`, with or without structured binding packs) is such a binding - a hard
// compile error. So should any of the paths exercised here fall back to reflection for a described
// record, this file stops compiling. The records are default-initializable (every member has an
// initializer), because building one member by member would have to brace-initialize the base too.

#include "../Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;

namespace
{

/// A base holding one column, which makes reflection-cpp's decomposition of a deriving record ill-formed.
struct NotDecomposable
{
    Field<int32_t, SqlRealName { "Marker" }> marker { 7 };
};

} // namespace

struct DescriptorOnlyArtist;
struct DescriptorOnlyAlbum;

struct DescriptorOnlyArtist: NotDecomposable
{
    Field<int32_t, PrimaryKey::AutoAssign, SqlRealName { "ArtistId" }> artistId {};
    Field<SqlAnsiString<64>, SqlRealName { "ArtistName" }> name { "" };

    HasMany<DescriptorOnlyAlbum> albums {};
};

struct DescriptorOnlyAlbum: NotDecomposable
{
    Field<int32_t, PrimaryKey::AutoAssign, SqlRealName { "AlbumId" }> albumId {};
    Field<SqlAnsiString<64>, SqlRealName { "Title" }> title { "" };
    BelongsTo<Member(DescriptorOnlyArtist::artistId), SqlRealName { "ArtistId" }> artist { 0 };
};

template <>
struct Lightweight::Description<DescriptorOnlyArtist>
{
    static constexpr std::size_t FieldCount = 4;
    using Members = Lightweight::RecordMemberList<&DescriptorOnlyArtist::marker,
                                                  &DescriptorOnlyArtist::artistId,
                                                  &DescriptorOnlyArtist::name,
                                                  &DescriptorOnlyArtist::albums>;
    static constexpr std::array<std::string_view, 4> FieldNames = { "Marker", "ArtistId", "ArtistName", "albums" };
};

template <>
struct Lightweight::Description<DescriptorOnlyAlbum>
{
    static constexpr std::size_t FieldCount = 4;
    using Members = Lightweight::RecordMemberList<&DescriptorOnlyAlbum::marker,
                                                  &DescriptorOnlyAlbum::albumId,
                                                  &DescriptorOnlyAlbum::title,
                                                  &DescriptorOnlyAlbum::artist>;
    static constexpr std::array<std::string_view, 4> FieldNames = { "Marker", "AlbumId", "Title", "ArtistId" };
};

static_assert(DataMapperRecord<DescriptorOnlyArtist>);
static_assert(DataMapperRecord<DescriptorOnlyAlbum>);

// MemberIndexOf reads the position from the descriptor's member list.
static_assert(MemberIndexOf<Member(DescriptorOnlyArtist::artistId)> == 1);
static_assert(MemberIndexOf<Member(DescriptorOnlyArtist::name)> == 2);
static_assert(MemberIndexOf<Member(DescriptorOnlyArtist::albums)> == 3);
static_assert(MemberIndexOf<Member(DescriptorOnlyAlbum::artist)> == 3);
static_assert(Description<DescriptorOnlyAlbum>::Members::IndexOf<&DescriptorOnlyArtist::name> == 4,
              "a member of another record is not in the list");

TEST_CASE("CallOnRecordMembers names each member after its descriptor entry", "[DataMapper][Description][issue728]")
{
    auto album = DescriptorOnlyAlbum {};
    auto names = std::vector<std::string_view> {};
    auto addresses = std::vector<void const*> {};
    CallOnRecordMembers(album, [&](std::string_view name, auto const& member) {
        names.emplace_back(name);
        addresses.emplace_back(&member);
    });

    CHECK(names == std::vector<std::string_view> { "Marker", "AlbumId", "Title", "ArtistId" });
    CHECK(addresses == std::vector<void const*> { &album.marker, &album.albumId, &album.title, &album.artist });
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Described record goes through the DataMapper without reflection",
                 "[DataMapper][Description][issue728]")
{
    auto dm = DataMapper();
    dm.CreateTables<DescriptorOnlyArtist, DescriptorOnlyAlbum>();

    auto artist = DescriptorOnlyArtist {};
    artist.name = "AC/DC";
    dm.Create<DataMapperOptions { .loadRelations = false }>(artist);

    auto album = DescriptorOnlyAlbum {};
    album.title = "Powerage";
    album.artist = artist;
    dm.Create<DataMapperOptions { .loadRelations = false }>(album);

    SECTION("Inspect lists every member by its column name")
    {
        auto const text = DataMapper::Inspect(album);
        CHECK(text.contains("AlbumId"));
        CHECK(text.contains("Powerage"));
    }

    SECTION("Update writes the modified field")
    {
        CHECK(!dm.IsModified(album));
        album.title = "Highway to Hell";
        CHECK(dm.IsModified(album));
        dm.Update(album);
        CHECK(!dm.IsModified(album));

        auto const reread = dm.QuerySingle<DescriptorOnlyAlbum>(album.albumId);
        REQUIRE(reread.has_value());
        if (!reread.has_value())
            return;
        CHECK(reread->title.Value() == "Highway to Hell");
        CHECK(reread->marker.Value() == 7);
    }

    SECTION("With<BelongsTo> preloads the owner")
    {
        auto albums = dm.Query<DescriptorOnlyAlbum>().With<Member(DescriptorOnlyAlbum::artist)>().All();
        REQUIRE(albums.size() == 1);
        CHECK(albums.front().artist.Record().value().get().name.Value() == "AC/DC");
    }

    SECTION("With<HasMany> preloads the children")
    {
        auto artists = dm.Query<DescriptorOnlyArtist>().With<Member(DescriptorOnlyArtist::albums)>().All();
        REQUIRE(artists.size() == 1);
        CHECK(artists.front().albums.Count().value() == 1);
    }

    SECTION("A partial-column read selects members by descriptor index")
    {
        auto const albums = dm.Query<DescriptorOnlyAlbum>()
                                .Where(FieldNameOf<Member(DescriptorOnlyAlbum::title)>, "=", "Powerage")
                                .All<Member(DescriptorOnlyAlbum::albumId), Member(DescriptorOnlyAlbum::title)>();
        REQUIRE(albums.size() == 1);
        CHECK(albums.front().title.Value() == "Powerage");
        CHECK(albums.front().albumId.Value() == album.albumId.Value());
    }
}
