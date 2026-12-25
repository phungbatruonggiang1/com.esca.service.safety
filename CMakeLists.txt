cmake_minimum_required(VERSION 3.16)
project(esca-safety VERSION 0.1.0 LANGUAGES CXX)

# The M7 services of the ESCA platform (SDD-71 to SDD-74):
#   esca-healthd   measurements and service states   vn.sparc.esca.Health1
#   esca-guardd    protection level, write decisions vn.sparc.esca.Guard1
#   esca-logd      the Event Log                      vn.sparc.esca.Log1
#   esca-powerd    power modes, budgets, shutdown     vn.sparc.esca.Power1

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
pkg_check_modules(ESCACORE REQUIRED IMPORTED_TARGET esca-core)

add_compile_options(-Wall -Wextra)

add_library(safety-logic STATIC
    src/health/collectors.cpp src/health/history.cpp
    src/guard/rules.cpp src/guard/policy.cpp
    src/log/event_log.cpp
    src/power/power_model.cpp)
target_include_directories(safety-logic PUBLIC src/health src/guard src/log src/power)
target_link_libraries(safety-logic PUBLIC nlohmann_json::nlohmann_json PkgConfig::ESCACORE)

foreach(svc health guard log power)
    add_executable(esca-${svc}d src/${svc}/main.cpp)
    target_link_libraries(esca-${svc}d PRIVATE safety-logic PkgConfig::ESCACORE)
    install(TARGETS esca-${svc}d RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
endforeach()

install(DIRECTORY data/systemd/ DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system)
install(DIRECTORY data/dbus/ DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/system.d)
install(DIRECTORY data/defaults/ DESTINATION ${CMAKE_INSTALL_DATADIR}/esca)

option(ESCA_SAFETY_TESTS "Build the tests" ON)
if(ESCA_SAFETY_TESTS)
    add_executable(safety-test test/safety_test.cpp)
    target_link_libraries(safety-test PRIVATE safety-logic)
    enable_testing()
    add_test(NAME safety-test COMMAND safety-test)
endif()
