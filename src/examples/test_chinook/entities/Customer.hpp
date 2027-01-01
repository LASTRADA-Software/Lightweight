// File is automatically generated using ddl2cpp.
#pragma once

#include "Employee.hpp"

#if !defined(LIGHTWEIGHT_BUILD_MODULES)
    #include <Lightweight/DataMapper/DataMapper.hpp>
#endif

#include <array>
#include <string_view>

struct Invoice;

struct Customer final
{
    static constexpr std::string_view TableName = "Customer";

    Light::Field<int32_t, Light::PrimaryKey::AutoAssign, Light::SqlRealName { "CustomerId" }> CustomerId {};
    Light::Field<Light::SqlDynamicUtf16String<40>, Light::SqlRealName { "FirstName" }> FirstName;
    Light::Field<Light::SqlDynamicUtf16String<20>, Light::SqlRealName { "LastName" }> LastName;
    Light::Field<std::optional<Light::SqlDynamicUtf16String<80>>, Light::SqlRealName { "Company" }> Company {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<70>>, Light::SqlRealName { "Address" }> Address {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "City" }> City {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "State" }> State {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "Country" }> Country {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<10>>, Light::SqlRealName { "PostalCode" }> PostalCode {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<24>>, Light::SqlRealName { "Phone" }> Phone {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<24>>, Light::SqlRealName { "Fax" }> Fax {};
    Light::Field<Light::SqlDynamicUtf16String<60>, Light::SqlRealName { "Email" }> Email;
    Light::BelongsTo<&Employee::EmployeeId, Light::SqlRealName { "SupportRepId" }, Light::SqlNullable::Null> SupportRepId {};

    Light::HasMany<struct Invoice> Invoice_1 {};
};

template <>
struct Lightweight::Description<struct Customer>
{
    static constexpr std::size_t FieldCount = 14;
    using Members = Lightweight::RecordMemberList<&Customer::CustomerId,
                                                  &Customer::FirstName,
                                                  &Customer::LastName,
                                                  &Customer::Company,
                                                  &Customer::Address,
                                                  &Customer::City,
                                                  &Customer::State,
                                                  &Customer::Country,
                                                  &Customer::PostalCode,
                                                  &Customer::Phone,
                                                  &Customer::Fax,
                                                  &Customer::Email,
                                                  &Customer::SupportRepId,
                                                  &Customer::Invoice_1>;
    static constexpr std::array<std::string_view, 14> FieldNames = { "CustomerId",   "FirstName", "LastName", "Company",
                                                                     "Address",      "City",      "State",    "Country",
                                                                     "PostalCode",   "Phone",     "Fax",      "Email",
                                                                     "SupportRepId", "Invoice_1" };
};
