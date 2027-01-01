// File is automatically generated using ddl2cpp.
#pragma once

#include "Album.hpp"
#include "Genre.hpp"
#include "Mediatype.hpp"

#if !defined(LIGHTWEIGHT_BUILD_MODULES)
    #include <Lightweight/DataMapper/DataMapper.hpp>
#endif

#include <array>
#include <string_view>

struct Invoiceline;

struct Track final
{
    static constexpr std::string_view TableName = "Track";

    Light::Field<int32_t, Light::PrimaryKey::AutoAssign, Light::SqlRealName { "TrackId" }> TrackId {};
    Light::Field<Light::SqlDynamicUtf16String<200>, Light::SqlRealName { "Name" }> Name;
    Light::BelongsTo<&Album::AlbumId, Light::SqlRealName { "AlbumId" }, Light::SqlNullable::Null> AlbumId {};
    Light::BelongsTo<&Mediatype::MediaTypeId, Light::SqlRealName { "MediaTypeId" }> MediaTypeId;
    Light::BelongsTo<&Genre::GenreId, Light::SqlRealName { "GenreId" }, Light::SqlNullable::Null> GenreId {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<220>>, Light::SqlRealName { "Composer" }> Composer {};
    Light::Field<int32_t, Light::SqlRealName { "Milliseconds" }> Milliseconds;
    Light::Field<std::optional<int32_t>, Light::SqlRealName { "Bytes" }> Bytes {};
    Light::Field<Light::SqlNumeric<10, 2>, Light::SqlRealName { "UnitPrice" }> UnitPrice;

    Light::HasMany<struct Invoiceline> InvoiceLine {};
};

template <>
struct Lightweight::Description<struct Track>
{
    static constexpr std::size_t FieldCount = 10;
    using Members = Lightweight::RecordMemberList<&Track::TrackId,
                                                  &Track::Name,
                                                  &Track::AlbumId,
                                                  &Track::MediaTypeId,
                                                  &Track::GenreId,
                                                  &Track::Composer,
                                                  &Track::Milliseconds,
                                                  &Track::Bytes,
                                                  &Track::UnitPrice,
                                                  &Track::InvoiceLine>;
    static constexpr std::array<std::string_view, 10> FieldNames = { "TrackId",      "Name",    "AlbumId",
                                                                     "MediaTypeId",  "GenreId", "Composer",
                                                                     "Milliseconds", "Bytes",   "UnitPrice",
                                                                     "InvoiceLine" };
};
