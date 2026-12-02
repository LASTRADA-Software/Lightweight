// SPDX-License-Identifier: Apache-2.0

// An application that never sets the default connect info. In a build without the ODBC driver
// (Driver::RefusesUnsetDefaultConnectInfo), a default-constructed SqlConnection or DataMapper must fail with SQLSTATE
// 08001 naming SqlConnection::SetDefaultConnectInfo, as a failed connect does (SqlException), and no connection may
// be reported opened (SqlLogger::OnConnectionOpened) on the way: the refusal comes before a session to the private
// temporary database that an empty SqliteConnectInfo, the unset default there, names. In a build with ODBC it checks
// nothing: the unset default is an empty connection string, which the driver manager refuses.
//
// The test passes iff this process exits with status 0.

#include <Lightweight/DataMapper/DataMapper.hpp>
#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlLogger.hpp>

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <functional>
#include <print>
#include <string_view>

#include <NoErrorDialogs.hpp>

using namespace Lightweight;

namespace
{

/// Counts the connections reported opened; any is a failure of this test.
class OpenedConnectionCounter final: public SqlLogger::Null
{
  public:
    void OnConnectionOpened(SqlConnection const& /*connection*/) override
    {
        ++_opened;
    }

    /// @return The number of connections reported opened so far.
    [[nodiscard]] std::size_t Opened() const noexcept
    {
        return _opened;
    }

  private:
    std::size_t _opened = 0;
};

/// Runs @p construct, which is to fail as a connect from an unset default does.
/// @param what What @p construct constructs, for the report.
/// @param construct Constructs it.
/// @return Whether it failed with SQLSTATE 08001 and a message naming SetDefaultConnectInfo.
bool RefusesUnsetDefault(std::string_view what, std::function<void()> const& construct)
{
    try
    {
        construct();
        std::println(stderr, "{}: constructed, although no default connect info is set", what);
        return false;
    }
    catch (SqlException const& error)
    {
        auto const& info = error.info();
        if (info.sqlState == "08001" && info.message.contains("SetDefaultConnectInfo"))
            return true;
        std::println(stderr,
                     "{}: failed with {} \"{}\", expected 08001 naming SetDefaultConnectInfo",
                     what,
                     info.sqlState,
                     info.message);
        return false;
    }
}

/// Checks the refusal of the unset default; unused in a build with the ODBC driver.
/// @return The exit status.
[[maybe_unused]] int CheckRefusal()
{
    // Static, so that it outlives every connection reporting to it; replaced by the null logger before returning.
    static auto counter = OpenedConnectionCounter {};
    SqlLogger::SetLogger(counter);

    auto passed = RefusesUnsetDefault("SqlConnection {}", [] { auto const connection = SqlConnection {}; });
    passed = RefusesUnsetDefault("DataMapper {}", [] { auto const mapper = DataMapper {}; }) && passed;

    SqlLogger::SetLogger(SqlLogger::NullLogger());

    if (counter.Opened() != 0)
    {
        std::println(stderr, "{} connection(s) reported opened, although no default connect info is set", counter.Opened());
        passed = false;
    }
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}

} // namespace

int main()
{
    Lightweight::Tools::DisableErrorDialogs();

    try
    {
        if constexpr (Driver::RefusesUnsetDefaultConnectInfo)
            return CheckRefusal();
        else
        {
            std::println("UnsetDefaultConnectInfoTest: nothing to check in a build with the ODBC driver");
            return EXIT_SUCCESS;
        }
    }
    catch (std::exception const& error)
    {
        std::println(stderr, "UnsetDefaultConnectInfoTest: {}", error.what());
        return EXIT_FAILURE;
    }
}
