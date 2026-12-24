// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Api.hpp"
#include "SqlDataBinder.hpp"
#include "SqlError.hpp"

#include <cstdio>
#include <functional>
#include <source_location>
#include <string_view>
#include <utility>

namespace Lightweight
{

class SqlConnection;

struct SqlVariant;

/// @ingroup CoreApi
/// Represents a logger for SQL operations.
class SqlLogger
{
  public:
    /// Mandates the support for logging bind operations.
    enum class SupportBindLogging : uint8_t
    {
        No,
        Yes
    };

    LIGHTWEIGHT_API SqlLogger();
    /// Default copy constructor.
    LIGHTWEIGHT_API SqlLogger(SqlLogger const& /*other*/) = default;
    /// Default move constructor.
    LIGHTWEIGHT_API SqlLogger(SqlLogger&& /*other*/) = default;
    /// Default copy assignment operator.
    LIGHTWEIGHT_API SqlLogger& operator=(SqlLogger const& /*other*/) = default;
    /// Default move assignment operator.
    LIGHTWEIGHT_API SqlLogger& operator=(SqlLogger&& /*other*/) = default;
    LIGHTWEIGHT_API virtual ~SqlLogger() = default;

    /// Type definition for a function that writes messages.
    using MessageWriter = std::function<void(std::string /*message*/)>;

    /// Constructs a new logger.
    ///
    /// @param supportBindLogging Indicates if the logger should support bind logging.
    /// @param writer Optional message writer function for log output.
    LIGHTWEIGHT_API explicit SqlLogger(SupportBindLogging supportBindLogging, MessageWriter writer = {});

    /// Sets the logging sink for the logger.
    ///
    /// The built-in loggers call the sink for one message at a time, even when statements on several
    /// threads log at once, so the sink itself need not be thread-safe. Replacing the sink is not
    /// synchronized: do it while no other thread is logging.
    ///
    /// @param writer A function that takes a message string and writes it to the desired output.
    LIGHTWEIGHT_API void SetLoggingSink(MessageWriter writer = {});

    /// Invoked on a warning.
    virtual void OnWarning(std::string_view const& message) = 0;

    /// Invoked on ODBC SQL error occurred.
    virtual void OnError(SqlError errorCode, std::source_location sourceLocation = std::source_location::current()) = 0;

    /// Invoked an ODBC SQL error occurred, with extended error information.
    virtual void OnError(SqlErrorInfo const& errorInfo,
                         std::source_location sourceLocation = std::source_location::current()) = 0;

    /// Invoked when a scoped code region needs to be timed and logged. The region starts with this call.
    virtual void OnScopedTimerStart(std::string const& tag) = 0;

    /// Invoked when a scoped code region needs to be timed and logged. The region ends with this call.
    virtual void OnScopedTimerStop(std::string const& tag) = 0;

    /// Invoked when a connection is opened.
    virtual void OnConnectionOpened(SqlConnection const& connection) = 0;

    /// Invoked when a connection's session has ended: by @c SqlConnection::Close() (also from the destructor) or by
    /// a @c Connect() that replaces it, once for each session reported opened, after the driver disconnected. The
    /// connection can no longer query its server then; its identity (@c ConnectionId()) and connection string
    /// are still those of the ended session.
    virtual void OnConnectionClosed(SqlConnection const& connection) = 0;

    /// Invoked when a connection is idle.
    virtual void OnConnectionIdle(SqlConnection const& connection) = 0;

    /// Invoked when a connection is reused.
    virtual void OnConnectionReuse(SqlConnection const& connection) = 0;

    /// Invoked when a direct query is executed.
    virtual void OnExecuteDirect(std::string_view const& query) = 0;

    /// Invoked when a query is prepared.
    virtual void OnPrepare(std::string_view const& query) = 0;

    /// Invoked when an input parameter is bound.
    template <typename T>
    void OnBindInputParameter(std::string_view const& name, T&& value)
    {
        if (_supportsBindLogging)
        {
            using value_type = std::remove_cvref_t<T>;
            if constexpr (SqlDataBinderSupportsInspect<value_type>)
            {
                OnBind(name, std::string(SqlDataBinder<value_type>::Inspect(std::forward<T>(value))));
            }
        }
    }

    /// Invoked when an input parameter is bound, by name.
    virtual void OnBind(std::string_view const& name, std::string value) = 0;

    /// Invoked when a prepared query is executed.
    virtual void OnExecute(std::string_view const& query) = 0;

    /// Invoked when a batch of queries is executed
    virtual void OnExecuteBatch() = 0;

    /// Invoked when a row is fetched.
    virtual void OnFetchRow() = 0;

    /// @brief Invoked once per block-prefetch round-trip (one @c SQLFetchScroll that materialized a
    /// whole row block on the transparent prefetch path), with the number of rows the block yielded.
    ///
    /// Non-pure with an empty default so existing loggers need no change; override to observe how many
    /// network round-trips a query actually cost (N rows at depth D collapse to @c ceil(N/D) blocks).
    /// The argument is the number of rows materialized by this block fetch (0 at end of result set).
    virtual void OnFetchBlock(std::size_t /*rowsInBlock*/) {}

    /// Invoked when fetching is done.
    virtual void OnFetchEnd() = 0;

    /// @brief Invoked when an operation on a statement failed, naming that statement's own query.
    ///
    /// Non-pure so existing loggers need no change: the default forwards to @ref OnError. Unlike a query
    /// remembered from @ref OnPrepare or @ref OnExecute, which may belong to any statement of the process,
    /// @p query is the one the failure belongs to.
    ///
    /// @param errorInfo The diagnostics of the failure.
    /// @param query The statement's prepared query; empty if it has none, as after a direct execution.
    /// @param sourceLocation Where the failure was reported from.
    virtual void OnStatementError(SqlErrorInfo const& errorInfo,
                                  [[maybe_unused]] std::string_view query,
                                  std::source_location sourceLocation)
    {
        OnError(errorInfo, sourceLocation);
    }

    /// @brief Invoked when a prepared query is executed as one native batch (column-wise or row-wise),
    /// once per batch execution — never per row. A batch that falls back to executing row by row does
    /// not report this.
    ///
    /// Non-pure so existing loggers need no change: the default forwards to @ref OnExecuteBatch.
    ///
    /// @param query The query being executed.
    virtual void OnExecuteNativeBatch([[maybe_unused]] std::string_view query)
    {
        OnExecuteBatch();
    }

    class Null;

    /// Retrieves a null logger that does nothing.
    LIGHTWEIGHT_API static Null& NullLogger() noexcept;

    /// Retrieves a logger that logs to standard output.
    LIGHTWEIGHT_API static SqlLogger& StandardLogger();

    /// Retrieves a logger that logs to the trace logger.
    ///
    /// It follows each thread's statement work separately, so statements running on several threads
    /// at once each get lines of their own, naming their own query and bound values. A statement is
    /// expected to be driven by one thread from prepare to the end of its fetch, as the async layer
    /// does by offloading each call whole; one whose calls are split across threads -- a coroutine that
    /// binds, then resumes elsewhere to execute -- has its line written incomplete.
    LIGHTWEIGHT_API static SqlLogger& TraceLogger();

    /// Retrieves the currently configured logger.
    LIGHTWEIGHT_API static SqlLogger& GetLogger();

    /// Sets the current logger.
    ///
    /// The ownership of the logger is not transferred and remains with the caller. Statements and
    /// connections report to the current logger when they are destroyed, which for those owned by
    /// statics (such as the migration manager's) happens during static destruction. A logger installed
    /// here must therefore outlive them, or be replaced (e.g. by @ref NullLogger) before it is destroyed.
    /// The built-in loggers are never destroyed.
    ///
    /// The connection pool that relation loads borrow from is such a static: it closes its idle connections
    /// during static destruction and reports each close to the current logger. When the library is a Windows
    /// DLL, the statics of the executable are destroyed before the library's, so a logger that is a static
    /// object of the executable no longer exists at that point, and the process aborts at exit. Keep the
    /// previous logger from @ref GetLogger and set it again before @c main returns:
    ///
    /// @code
    /// auto& previousLogger = SqlLogger::GetLogger();
    /// SqlLogger::SetLogger(myLogger);
    /// // ... use the library ...
    /// SqlLogger::SetLogger(previousLogger);
    /// @endcode
    ///
    /// @param logger The logger to report to; it must stay alive while it is the current logger.
    LIGHTWEIGHT_API static void SetLogger(SqlLogger& logger);

  protected:
    /// The function used to write log messages.
    MessageWriter _messageWriter; // NOLINT(cppcoreguidelines-non-private-member-variables-in-classes)

  private:
    bool _supportsBindLogging = false;
};

class SqlLogger::Null: public SqlLogger
{
  public:
    void OnWarning(std::string_view const& /*message*/) override {}
    void OnError(SqlError /*errorCode*/, std::source_location /*sourceLocation*/) override {}
    void OnError(SqlErrorInfo const& /*errorInfo*/, std::source_location /*sourceLocation*/) override {}
    void OnScopedTimerStart(std::string const& /*tag*/) override {}
    void OnScopedTimerStop(std::string const& /*tag*/) override {}
    void OnConnectionOpened(SqlConnection const& /*connection*/) override {}
    void OnConnectionClosed(SqlConnection const& /*connection*/) override {}
    void OnConnectionIdle(SqlConnection const& /*connection*/) override {}
    void OnConnectionReuse(SqlConnection const& /*connection*/) override {}
    void OnExecuteDirect(std::string_view const& /*query*/) override {}
    void OnPrepare(std::string_view const& /*qurey*/) override {}
    void OnBind(std::string_view const& /*name*/, std::string /*value*/) override {}
    void OnExecute(std::string_view const& /*query*/) override {}
    void OnExecuteBatch() override {}
    void OnFetchRow() override {}
    void OnFetchEnd() override {}
};

/// A scoped timer for logging.
///
/// This class is used to measure the time spent in a code region and log it.
/// This is typically useful for performance analysis, to identify bottlenecks.
///
/// @see SqlLogger
class SqlScopedTimeLogger
{
  public:
    /// Default copy constructor.
    SqlScopedTimeLogger(SqlScopedTimeLogger const&) = default;
    SqlScopedTimeLogger(SqlScopedTimeLogger&&) = delete;
    /// Default copy assignment operator.
    SqlScopedTimeLogger& operator=(SqlScopedTimeLogger const&) = default;
    SqlScopedTimeLogger& operator=(SqlScopedTimeLogger&&) = delete;
    /// Constructs a scoped time logger with the given tag.
    explicit SqlScopedTimeLogger(std::string tag):
        _tag { std::move(tag) }
    {
        SqlLogger::GetLogger().OnScopedTimerStart(_tag);
    }

    ~SqlScopedTimeLogger()
    {
        SqlLogger::GetLogger().OnScopedTimerStop(_tag);
    }

  private:
    std::string _tag;
};

namespace detail
{
    /// @brief Reports to the current logger from code that must not throw: the logger is user code free to throw, and
    /// whatever it throws is dropped, with a trace of that on stderr.
    /// @param report Called with the current logger.
    template <typename Report>
    void ReportToLogger(Report&& report) noexcept
    {
        try
        {
            std::forward<Report>(report)(SqlLogger::GetLogger());
        }
        catch (...)
        {
            (void) std::fputs("SqlLogger: the logger threw while an event was reported to it.\n", stderr);
        }
    }
} // namespace detail

} // namespace Lightweight
