// File is automatically generated using ddl2cpp.
#pragma once

#if !defined(LIGHTWEIGHT_BUILD_MODULES)
    #include <Lightweight/DataMapper/DataMapper.hpp>
#endif

#include <array>
#include <string_view>

struct Track;

struct Genre final
{
    static constexpr std::string_view TableName = "Genre";

    Light::Field<int32_t, Light::PrimaryKey::AutoAssign, Light::SqlRealName { "GenreId" }> GenreId {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<120>>, Light::SqlRealName { "Name" }> Name {};

    Light::HasMany<struct Track> Track_1 {};
};

template <>
struct Lightweight::Description<struct Genre>
{
    static constexpr std::size_t FieldCount = 3;
    using Members = Lightweight::RecordMemberList<&Genre::GenreId, &Genre::Name, &Genre::Track_1>;
    static constexpr std::array<std::string_view, 3> FieldNames = { "GenreId", "Name", "Track_1" };
};
