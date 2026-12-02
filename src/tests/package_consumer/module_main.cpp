// SPDX-License-Identifier: Apache-2.0
//
// Consumer of the installed Lightweight package built with the SQLite3 driver and with modules: the same as main.cpp,
// through `import Lightweight;` instead of the umbrella header. The standard headers it uses are its own includes: the
// module's global module fragment makes their names reachable, not visible.

#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <tuple>

import Lightweight;

#include "ConsumerBody.hpp"

int main()
{
    return RunConsumer("module consumer");
}
