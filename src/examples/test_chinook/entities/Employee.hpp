// File is automatically generated using ddl2cpp.
#pragma once

#if !defined(LIGHTWEIGHT_BUILD_MODULES)
    #include <Lightweight/DataMapper/DataMapper.hpp>
#endif

#include <array>
#include <string_view>

struct Customer;

struct Employee final
{
    static constexpr std::string_view TableName = "Employee";

    Light::Field<int32_t, Light::PrimaryKey::AutoAssign, Light::SqlRealName { "EmployeeId" }> EmployeeId {};
    Light::Field<Light::SqlDynamicUtf16String<20>, Light::SqlRealName { "LastName" }> LastName;
    Light::Field<Light::SqlDynamicUtf16String<20>, Light::SqlRealName { "FirstName" }> FirstName;
    Light::Field<std::optional<Light::SqlDynamicUtf16String<30>>, Light::SqlRealName { "Title" }> Title {};
    Light::BelongsTo<&::Employee::EmployeeId, Light::SqlRealName { "ReportsTo" }, Light::SqlNullable::Null> ReportsTo {};
    Light::Field<std::optional<Light::SqlDateTime>, Light::SqlRealName { "BirthDate" }> BirthDate {};
    Light::Field<std::optional<Light::SqlDateTime>, Light::SqlRealName { "HireDate" }> HireDate {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<70>>, Light::SqlRealName { "Address" }> Address {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "City" }> City {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "State" }> State {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<40>>, Light::SqlRealName { "Country" }> Country {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<10>>, Light::SqlRealName { "PostalCode" }> PostalCode {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<24>>, Light::SqlRealName { "Phone" }> Phone {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<24>>, Light::SqlRealName { "Fax" }> Fax {};
    Light::Field<std::optional<Light::SqlDynamicUtf16String<60>>, Light::SqlRealName { "Email" }> Email {};

    Light::HasMany<struct Customer> Customer_1 {};
    Light::HasMany<struct ::Employee> Employee;
};

template <>
struct Lightweight::Description<struct Employee>
{
    static constexpr std::size_t FieldCount = 17;
    using Members = Lightweight::RecordMemberList<&Employee::EmployeeId,
                                                  &Employee::LastName,
                                                  &Employee::FirstName,
                                                  &Employee::Title,
                                                  &Employee::ReportsTo,
                                                  &Employee::BirthDate,
                                                  &Employee::HireDate,
                                                  &Employee::Address,
                                                  &Employee::City,
                                                  &Employee::State,
                                                  &Employee::Country,
                                                  &Employee::PostalCode,
                                                  &Employee::Phone,
                                                  &Employee::Fax,
                                                  &Employee::Email,
                                                  &Employee::Customer_1,
                                                  &Employee::Employee>;
    static constexpr std::array<std::string_view, 17> FieldNames = {
        "EmployeeId", "LastName", "FirstName",  "Title", "ReportsTo", "BirthDate", "HireDate",   "Address", "City",
        "State",      "Country",  "PostalCode", "Phone", "Fax",       "Email",     "Customer_1", "Employee"
    };
};
