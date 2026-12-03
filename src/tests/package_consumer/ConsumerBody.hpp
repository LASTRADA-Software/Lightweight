// SPDX-License-Identifier: Apache-2.0
//
// The body both package consumers run, included after Lightweight is available (through the umbrella header in
// main.cpp, through `import Lightweight;` in module_main.cpp). It instantiates the library's templates the way an
// application does: a scalar read, a prepared statement with bound parameters, and a fetched string column.

#pragma once

/// Opens an in-memory SQLite database natively and checks what it reads back.
/// @param name The consumer's name, for its messages.
/// @return EXIT_SUCCESS when every value read is the one expected, EXIT_FAILURE otherwise.
inline int RunConsumer(char const* name)
{
    try
    {
        auto connection = Lightweight::SqlConnection { Lightweight::SqliteConnectInfo { .database = ":memory:" } };
        auto statement = Lightweight::SqlStatement { connection };

        // No std::optional comparison operator: through `import Lightweight;` it is reachable, not visible.
        if (auto const one = statement.ExecuteDirectScalar<int>("SELECT 1"); !one || *one != 1)
        {
            std::cerr << name << ": SELECT 1 did not read 1\n";
            return EXIT_FAILURE;
        }

        statement.ExecuteDirect("CREATE TABLE consumer (id INTEGER PRIMARY KEY, name TEXT NOT NULL)");
        statement.Prepare("INSERT INTO consumer (id, name) VALUES (?, ?)");
        std::ignore = statement.Execute(7, std::string { "seven" });

        statement.Prepare("SELECT name FROM consumer WHERE id = ?");
        auto cursor = statement.Execute(7);
        if (!cursor.FetchRow())
        {
            std::cerr << name << ": the inserted row was not found\n";
            return EXIT_FAILURE;
        }
        if (auto const value = cursor.GetColumn<std::string>(1); value != "seven")
        {
            std::cerr << name << ": read '" << value << "' instead of 'seven'\n";
            return EXIT_FAILURE;
        }
    }
    catch (std::exception const& e)
    {
        std::cerr << name << " failed: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << name << ": ok\n";
    return EXIT_SUCCESS;
}
