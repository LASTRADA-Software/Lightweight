// SPDX-License-Identifier: Apache-2.0
//
// Consumer of the installed Lightweight package built with the SQLite3 driver: opens an in-memory database natively
// and reads from it. Includes nothing of Lightweight but the package's umbrella header.

#include <Lightweight/Lightweight.hpp>

#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <tuple>

// clang-format off
#include "ConsumerBody.hpp" // needs Lightweight declared first
// clang-format on

int main()
{
    return RunConsumer("package consumer");
}
