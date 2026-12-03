// SPDX-License-Identifier: Apache-2.0

#include "../../DataBinder/UnicodeConverter.hpp"
#include "../../ImmortalInstance.hpp"
#include "../../SqlLogger.hpp"
#include "Diagnostics.hpp"
#include "SqlOdbcWide.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace Lightweight
{

// SqlErrorInfo::nativeErrorCode is driver-neutral; SQLGetDiagRec fills a SQLINTEGER, which is `long`
// on Windows and `int` elsewhere. Both are 32 bits wide, so the conversion below is lossless.
static_assert(sizeof(SQLINTEGER) == sizeof(std::int32_t), "SqlErrorInfo::nativeErrorCode must hold a SQLINTEGER");
static_assert(std::is_signed_v<SQLINTEGER>);

namespace
{
    /// The handles of connections to ANSI-only drivers, each mapped to its connection handle.
    struct AnsiOnlyHandles
    {
        std::mutex mutex;
        std::map<SQLHANDLE, SQLHDBC> connectionOf;
        // Lets the common case, no ANSI-only connection in the process, skip the lock.
        std::atomic<std::size_t> count { 0 };
    };

    /// Never destroyed: statements and connections owned by other statics (the migration manager's
    /// data mapper, an application global) unregister their handles during static destruction.
    AnsiOnlyHandles& AnsiOnlyHandleRegistry() noexcept
    {
        return detail::ImmortalInstance<AnsiOnlyHandles>();
    }
} // namespace

namespace detail
{
    void RegisterAnsiOnlyHandle(SQLHANDLE handle, SQLHDBC connection) noexcept
    {
        auto& registry = AnsiOnlyHandleRegistry();
        try
        {
            auto const lock = std::scoped_lock { registry.mutex };
            registry.connectionOf.insert_or_assign(handle, connection);
            registry.count.store(registry.connectionOf.size(), std::memory_order_relaxed);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            // Unrecorded, the handle's diagnostics are read wide: garbled non-ASCII, nothing worse.
        }
    }

    void UnregisterAnsiOnlyHandle(SQLHANDLE handle) noexcept
    {
        auto& registry = AnsiOnlyHandleRegistry();
        if (registry.count.load(std::memory_order_relaxed) == 0)
            return;
        auto const lock = std::scoped_lock { registry.mutex };
        auto const entry = registry.connectionOf.find(handle);
        if (entry == registry.connectionOf.end())
            return;
        auto const isConnection = entry->second == handle;
        registry.connectionOf.erase(entry);
        // A connection also takes along the statements recorded under it, whose free a closed
        // connection skips.
        if (isConnection)
            std::erase_if(registry.connectionOf, [handle](auto const& other) { return other.second == handle; });
        registry.count.store(registry.connectionOf.size(), std::memory_order_relaxed);
    }

    bool IsAnsiOnlyHandle(SQLHANDLE handle) noexcept
    {
        auto& registry = AnsiOnlyHandleRegistry();
        if (registry.count.load(std::memory_order_relaxed) == 0)
            return false;
        auto const lock = std::scoped_lock { registry.mutex };
        return registry.connectionOf.contains(handle);
    }
} // namespace detail

} // namespace Lightweight

namespace Lightweight::Driver::Odbc
{

namespace
{
    // Held in a function-local static rather than a namespace-scope global so there is no mutable
    // global variable and no static-initialization order concern.
    //
    // Not thread-local: a test installs a source around a scoped operation, and the async layer may
    // run that operation on a pool thread, which a thread_local would not reach. That means install
    // and read genuinely happen on different threads, so the slot is atomic - a plain pointer here
    // would be a data race that TSan reports. Relaxed ordering suffices: the caller owns the
    // pointee's lifetime and no data is published through this pointer.
    std::atomic<SqlDiagnosticSource*>& DiagnosticSourceSlot() noexcept
    {
        static std::atomic<SqlDiagnosticSource*> slot { nullptr };
        return slot;
    }

    /// The number of bytes of the UTF-8 sequence that starts with @p lead.
    [[nodiscard]] constexpr std::size_t Utf8SequenceLength(unsigned char lead) noexcept
    {
        if (lead >= 0xF0U)
            return 4;
        if (lead >= 0xE0U)
            return 3;
        if (lead >= 0xC0U)
            return 2;
        return 1;
    }

    /// The length of @p bytes without a trailing UTF-8 sequence that @p bytes cuts short.
    [[nodiscard]] std::size_t CompleteUtf8Length(std::string_view bytes) noexcept
    {
        auto start = bytes.size();
        while (start > 0 && (static_cast<unsigned char>(bytes[start - 1]) & 0xC0U) == 0x80U)
            --start; // Continuation bytes of the last sequence.
        if (start == 0)
            return bytes.size();
        auto const lead = static_cast<unsigned char>(bytes[start - 1]);
        return bytes.size() - (start - 1) >= Utf8SequenceLength(lead) ? bytes.size() : start - 1;
    }

    /// Reads diagnostic record @p record of @p handle through SQLGetDiagRec, for a driver that takes and
    /// returns text only through the ANSI entry points: its bytes are the driver's UTF-8, passed on
    /// unchanged, where the wide variant would widen each byte into a code unit of its own.
    std::optional<SqlErrorInfo> FromHandleNarrow(SQLSMALLINT handleType, SQLHANDLE handle, SQLSMALLINT record) noexcept
    {
        SqlErrorInfo info {};

        constexpr SQLSMALLINT SqlStateLen = 6; // 5 SQLSTATE chars + NUL
        constexpr SQLSMALLINT MessageBufferLen = 1024;
        std::array<SQLCHAR, SqlStateLen> sqlStateBuffer {};
        std::array<SQLCHAR, MessageBufferLen> messageBuffer {};
        SQLSMALLINT messageLength {};
        SQLINTEGER nativeErrorCode {};

        auto const rc = SQLGetDiagRec(handleType,
                                      handle,
                                      record,
                                      sqlStateBuffer.data(),
                                      &nativeErrorCode,
                                      messageBuffer.data(),
                                      MessageBufferLen,
                                      &messageLength);
        info.nativeErrorCode = static_cast<std::int32_t>(nativeErrorCode);
        if (!SQL_SUCCEEDED(rc))
            return std::nullopt;

        try
        {
            info.sqlState.assign(reinterpret_cast<char const*>(sqlStateBuffer.data()), SqlStateLen - 1);
            auto const messageBytes = std::clamp(messageLength, SQLSMALLINT { 0 }, SQLSMALLINT { MessageBufferLen - 1 });
            auto const message =
                std::string_view { reinterpret_cast<char const*>(messageBuffer.data()), static_cast<size_t>(messageBytes) };
            // A message longer than the buffer arrives cut, possibly inside a character.
            info.message.assign(message.substr(0, CompleteUtf8Length(message)));
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            // Out of memory on the failure path: report what could be kept rather than throw.
        }
        return info;
    }

    // Collect ODBC diagnostics via the wide-character variant. Calling SQLGetDiagRecW (rather
    // than the A variant) keeps us on the Unicode path the rest of the library uses, so
    // driver-side diagnostic text containing non-ASCII characters round-trips without going
    // through the system ANSI codepage - except for a handle of an ANSI-only driver, whose
    // UTF-8 text the A variant passes on intact (see detail::RegisterAnsiOnlyHandle). This
    // function is on the failure path itself and must never throw — encoding errors degrade
    // to a best-effort lossy conversion. Reads diagnostic record @p record of @p handle; std::nullopt
    // where there is none.
    std::optional<SqlErrorInfo> FromRecord(SQLSMALLINT handleType, SQLHANDLE handle, SQLSMALLINT record)
    {
        if (Lightweight::detail::IsAnsiOnlyHandle(handle))
            return FromHandleNarrow(handleType, handle, record);

        SqlErrorInfo info {};

        constexpr SQLSMALLINT SqlStateLen = 6; // 5 SQLSTATE chars + NUL
        constexpr SQLSMALLINT MessageBufferLen = 1024;
        std::array<SQLWCHAR, SqlStateLen> sqlStateBuffer {};
        std::array<SQLWCHAR, MessageBufferLen> messageBuffer {};
        SQLSMALLINT msgLen {};
        SQLINTEGER nativeErrorCode {};

        auto const rc = SQLGetDiagRecW(handleType,
                                       handle,
                                       record,
                                       sqlStateBuffer.data(),
                                       &nativeErrorCode,
                                       messageBuffer.data(),
                                       MessageBufferLen,
                                       &msgLen);
        info.nativeErrorCode = static_cast<std::int32_t>(nativeErrorCode);
        if (!SQL_SUCCEEDED(rc))
            return std::nullopt;

        // The SQLWCHAR ↔ char16_t layout invariant lives in SqlOdbcWide.hpp; the buffers
        // we just filled are reinterpretable as char16_t under that same assumption.
        auto const sqlStateChars = static_cast<size_t>(SqlStateLen - 1); // SQLSTATE is exactly 5 chars
        auto const sqlStateUtf8 =
            ToUtf8(std::u16string_view { reinterpret_cast<char16_t const*>(sqlStateBuffer.data()), sqlStateChars });
        info.sqlState.assign(reinterpret_cast<char const*>(sqlStateUtf8.data()), sqlStateUtf8.size());

        auto const messageChars =
            msgLen > 0 ? std::min(static_cast<SQLSMALLINT>(MessageBufferLen - 1), msgLen) : SQLSMALLINT { 0 };
        auto const messageUtf8 = ToUtf8(std::u16string_view { reinterpret_cast<char16_t const*>(messageBuffer.data()),
                                                              static_cast<size_t>(messageChars) });
        info.message.assign(reinterpret_cast<char const*>(messageUtf8.data()), messageUtf8.size());

        return info;
    }

    /// Reads the first diagnostic record of @p handle (see FromRecord()).
    SqlErrorInfo FromHandle(SQLSMALLINT handleType, SQLHANDLE handle)
    {
        // Tests may substitute the driver as the source of diagnostics, so error paths can be driven
        // without provoking a real failure. Null in production, and only reached once a call has
        // already failed - the success path never gets here.
        if (auto* const source = GetDiagnosticSource())
            return source->Diagnose(handleType, handle);
        return FromRecord(handleType, handle, 1).value_or(SqlErrorInfo {});
    }

    // Atomic because the slot is deliberately not thread_local: a test installs a source around a
    // scoped operation and the async layer may run that operation on a pool thread. Install and
    // read therefore happen on different threads, which a plain pointer would make a data race
    // that TSan reports. Relaxed ordering is enough - the pointee's lifetime is owned by the
    // caller, and no data is published through this pointer.
    std::atomic<SqlFaultSource*>& FaultSourceSlot() noexcept
    {
        static std::atomic<SqlFaultSource*> slot { nullptr };
        return slot;
    }

    /// Shared body of the checked-call helpers. `SQLHSTMT` and `SQLHDBC` are the same opaque
    /// handle type, so the two cannot be overloads and differ only in which @ref SqlFaultSource
    /// virtual decides the injection.
    ///
    /// @param result The ODBC return code to check.
    /// @param handle The handle @p result came from; the fault source is never consulted for a null
    ///               one.
    /// @param nextFailure Asks the installed fault source whether to inject.
    /// @return The verdict for @p result, plus the injected diagnostic when one was injected.
    template <typename NextFailure>
    detail::OdbcCallOutcome CheckOdbcCallOn(SQLRETURN result, SQLHANDLE handle, NextFailure const& nextFailure)
    {
        // A genuine failure short-circuits before the fault source is consulted: injection only
        // ever turns a success into a failure, never the reverse. The diagnostic for this one is on
        // the handle, so none is carried here.
        if (!SQL_SUCCEEDED(result))
            return { .succeeded = false, .injectedError = std::nullopt };

        // Mirrors RequireSuccess: only a test ever installs a source, so this is one extra null
        // check on the success path when none is installed.
        auto* const faultSource = GetFaultSource();
        if (faultSource == nullptr) [[likely]]
            return { .succeeded = true, .injectedError = std::nullopt };

        // Mirrors RequireSuccess's null-handle guard: a call made while the handle is not yet (or no
        // longer) fully valid must not be disturbed by injection - it would risk leaving a
        // half-constructed or half-destroyed owner behind.
        if (handle == nullptr)
            return { .succeeded = true, .injectedError = std::nullopt };

        // The injected diagnostic travels with the verdict rather than being dropped: the real call
        // succeeded, so the handle holds no diagnostic records for a caller to inspect instead.
        auto injectedError = nextFailure(*faultSource);
        auto const succeeded = !injectedError.has_value();
        return { .succeeded = succeeded, .injectedError = std::move(injectedError) };
    }
} // namespace

void SetDiagnosticSource(SqlDiagnosticSource* source)
{
    DiagnosticSourceSlot().store(source, std::memory_order_relaxed);
}

SqlDiagnosticSource* GetDiagnosticSource() noexcept
{
    return DiagnosticSourceSlot().load(std::memory_order_relaxed);
}

SqlErrorInfo Diagnose(Statement const& stmt)
{
    return FromHandle(SQL_HANDLE_STMT, stmt.handle);
}

SqlErrorInfo DiagnoseFirstError(Statement const& stmt)
{
    if (auto* const source = GetDiagnosticSource())
        return source->Diagnose(SQL_HANDLE_STMT, stmt.handle);
    auto first = std::optional<SqlErrorInfo> {};
    for (auto const record: std::views::iota(SQLSMALLINT { 1 }, std::numeric_limits<SQLSMALLINT>::max()))
    {
        auto info = FromRecord(SQL_HANDLE_STMT, stmt.handle, record);
        if (!info)
            break;
        if (!info->sqlState.starts_with("01"))
            return std::move(*info);
        if (!first)
            first = std::move(info);
    }
    return std::move(first).value_or(SqlErrorInfo {});
}

SqlErrorInfo Diagnose(Connection const& connection)
{
    if (connection.dbc == SQL_NULL_HDBC && connection.env != SQL_NULL_HENV)
        return FromHandle(SQL_HANDLE_ENV, connection.env);
    return FromHandle(SQL_HANDLE_DBC, connection.dbc);
}

void LogIfFailed(Statement const& stmt, SqlResult result, std::source_location location)
{
    if (Succeeded(result))
        return;

    SqlLogger::GetLogger().OnError(Diagnose(stmt), location);
}

void SetFaultSource(SqlFaultSource* source) noexcept
{
    FaultSourceSlot().store(source, std::memory_order_relaxed);
}

SqlFaultSource* GetFaultSource() noexcept
{
    return FaultSourceSlot().load(std::memory_order_relaxed);
}

void RequireSuccess(Statement const& stmt, SqlResult result, std::source_location location)
{
    if (Succeeded(result))
    {
        // Costs one null check on the success path. Only a test ever installs a source; with none
        // configured this is exactly the early return it replaced.
        auto* const faultSource = GetFaultSource();
        if (faultSource == nullptr) [[likely]]
            return;

        // Never inject where the handle is not yet valid. RequireSuccess also guards SQLAllocHandle
        // during SqlStatement construction; throwing there would unwind out of the constructor with
        // the handle already allocated but not yet owned, so the destructor never runs and the
        // handle leaks. Skipping the null handle makes that safe by construction instead of relying
        // on every fault source to filter the call site itself.
        if (stmt.handle == SQL_NULL_HSTMT)
            return;

        auto injected = faultSource->NextFailure(stmt.handle, location);
        if (!injected)
            return;

        throw SqlException(*std::move(injected));
    }

    auto const errorInfo = Diagnose(stmt);
    switch (ClassifyResult(result, errorInfo))
    {
        case SqlFailureAction::ThrowInvalidArgument:
            throw std::invalid_argument(
                std::format("SQL error: {} in {}:{}", errorInfo, location.file_name(), location.line()));
        case SqlFailureAction::ThrowSqlException:
            throw SqlException(errorInfo);
        case SqlFailureAction::None:
            break;
    }
}

namespace detail
{
    OdbcCallOutcome CheckOdbcCall(SQLRETURN result, SQLHSTMT hStmt, std::source_location sourceLocation)
    {
        return CheckOdbcCallOn(
            result, hStmt, [&](SqlFaultSource& source) { return source.NextFailure(hStmt, sourceLocation); });
    }

    OdbcCallOutcome CheckOdbcConnectionCall(SQLRETURN result, SQLHDBC hDbc, std::source_location sourceLocation)
    {
        return CheckOdbcCallOn(
            result, hDbc, [&](SqlFaultSource& source) { return source.NextConnectionFailure(hDbc, sourceLocation); });
    }
} // namespace detail

} // namespace Lightweight::Driver::Odbc
