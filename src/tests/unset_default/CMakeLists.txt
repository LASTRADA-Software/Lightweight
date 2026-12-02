# An application that never sets the default connect info: in a build without the ODBC driver, a default-constructed
# connection and data mapper refuse with 08001, and no connection is reported opened, instead of opening the private
# temporary database an empty SqliteConnectInfo names (Driver::RefusesUnsetDefaultConnectInfo). Its own process, since
# the default is process-wide and LightweightTest sets it. It builds everywhere; it is a test only where the refusal
# applies.
add_executable(UnsetDefaultConnectInfoTest main.cpp)
target_link_libraries(UnsetDefaultConnectInfoTest PRIVATE Lightweight)
# Header-only NoErrorDialogs.hpp; nothing else from tools_shared is linked.
target_include_directories(UnsetDefaultConnectInfoTest PRIVATE ${PROJECT_SOURCE_DIR}/src/tools/shared)

if(NOT LIGHTWEIGHT_HAS_ODBC)
    add_test(NAME UnsetDefaultConnectInfoTest
        COMMAND UnsetDefaultConnectInfoTest
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    )
endif()
