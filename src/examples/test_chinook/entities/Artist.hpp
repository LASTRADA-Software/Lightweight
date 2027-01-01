// File is automatically generated using ddl2cpp.
#pragma once

#if !defined(LIGHTWEIGHT_BUILD_MODULES)
    #include <Lightweight/DataMapper/DataMapper.hpp>
#endif

#include <array>
#include <string_view>

struct Album;

struct Artist final
{
    static constexpr std::string_view TableName = "Artist";

    Light::Field<int32_t, Light::PrimaryKey::AutoAssign, Light::SqlRealName { "ArtistId" }> ArtistId {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<120>>, Light::SqlRealName { "Name" }> Name {};

    Light::HasMany<struct Album> Album_1 {};
};

template <>
struct Lightweight::Description<struct Artist>
{
    static constexpr std::size_t FieldCount = 3;
    using Members = Lightweight::RecordMemberList<&Artist::ArtistId, &Artist::Name, &Artist::Album_1>;
    static constexpr std::array<std::string_view, 3> FieldNames = { "ArtistId", "Name", "Album_1" };
};
