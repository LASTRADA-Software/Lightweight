// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlLogger.hpp>

#include <algorithm>
#include <cstddef>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

/// Installs itself as the SqlLogger for its lifetime (restoring the previous one in its destructor) and records every
/// OnWarning message, every OnError diagnostic and the driver of every OnConnectionOpened, so a test can observe that a
/// diagnostic fired (or did not) - for example that a recovery arm really ran rather than merely that its gate was
/// passed.
class CapturingWarningLogger: public Lightweight::SqlLogger::Null
{
  public:
    /// Installs this logger as the active one.
    CapturingWarningLogger():
        _previous { &Lightweight::SqlLogger::GetLogger() }
    {
        Lightweight::SqlLogger::SetLogger(*this);
    }

    /// Restores the logger that was active when this one was constructed.
    ~CapturingWarningLogger() override
    {
        Lightweight::SqlLogger::SetLogger(*_previous);
    }

    CapturingWarningLogger(CapturingWarningLogger const&) = delete;
    CapturingWarningLogger(CapturingWarningLogger&&) = delete;
    CapturingWarningLogger& operator=(CapturingWarningLogger const&) = delete;
    CapturingWarningLogger& operator=(CapturingWarningLogger&&) = delete;

    /// Records @p message.
    /// @param message The warning.
    void OnWarning(std::string_view const& message) override
    {
        _warnings.emplace_back(message);
    }

    /// Records @p errorInfo.
    /// @param errorInfo The diagnostic.
    void OnError(Lightweight::SqlErrorInfo const& errorInfo, std::source_location /*sourceLocation*/) override
    {
        _errors.emplace_back(errorInfo);
    }

    /// Counts an opened connection and records its driver.
    /// @param connection The connection that was opened.
    void OnConnectionOpened(Lightweight::SqlConnection const& connection) override
    {
        ++_connectionsOpened;
        _driversOpened.push_back(connection.DriverId());
    }

    /// @param needle Substring to look for.
    /// @return How many captured warnings contain @p needle.
    [[nodiscard]] std::size_t CountWarningsContaining(std::string_view needle) const
    {
        return static_cast<std::size_t>(
            std::ranges::count_if(_warnings, [needle](std::string const& w) { return w.contains(needle); }));
    }

    /// @return How many connections were opened while this logger was active.
    [[nodiscard]] std::size_t ConnectionsOpened() const noexcept
    {
        return _connectionsOpened;
    }

    /// @return The driver of every connection opened while this logger was active, in order.
    [[nodiscard]] std::vector<Lightweight::SqlDriverId> const& DriversOpened() const noexcept
    {
        return _driversOpened;
    }

    /// @param needle Substring to look for.
    /// @return Whether any captured warning contains @p needle.
    [[nodiscard]] bool AnyWarningContains(std::string_view needle) const
    {
        return std::ranges::any_of(_warnings, [needle](std::string const& w) { return w.contains(needle); });
    }

    /// @param sqlState The five-character SQLSTATE to look for.
    /// @return Whether any diagnostic reported through @c OnError carries @p sqlState.
    [[nodiscard]] bool AnyErrorHasState(std::string_view sqlState) const
    {
        return std::ranges::any_of(
            _errors, [sqlState](Lightweight::SqlErrorInfo const& e) { return std::string_view { e.sqlState } == sqlState; });
    }

    /// @return Every warning captured so far, in order.
    [[nodiscard]] std::vector<std::string> const& Warnings() const noexcept
    {
        return _warnings;
    }

    /// @return Every diagnostic reported through @c OnError so far, in order.
    [[nodiscard]] std::vector<Lightweight::SqlErrorInfo> const& Errors() const noexcept
    {
        return _errors;
    }

  private:
    Lightweight::SqlLogger* _previous;
    std::vector<std::string> _warnings;
    std::vector<Lightweight::SqlErrorInfo> _errors;
    std::size_t _connectionsOpened {};
    std::vector<Lightweight::SqlDriverId> _driversOpened;
};
