cmake_minimum_required(VERSION 3.25)

project(e39pim-bridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

# Shown by StatusService (BridgeStatus.bridge_version / akonadi_version);
# scripts/build-container.sh passes git describe and the image's KDE Gear
# release.
set(E39PIM_VERSION "unknown" CACHE STRING "Bridge version (git describe)")
set(E39PIM_KDE_GEAR_VERSION "" CACHE STRING "KDE Gear release Akonadi comes from, e.g. 26.04.2")

# KDE's CMake modules; Akonadi's CMake config uses them.
find_package(ECM REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui DBus Network Sql)
find_package(KF6CoreAddons REQUIRED)
find_package(KF6CalendarCore REQUIRED)
find_package(KPim6CalendarUtils REQUIRED)
find_package(KPim6Akonadi REQUIRED)
find_package(KPim6GAPI REQUIRED)
find_package(Qt6Keychain REQUIRED)
find_package(KPim6Mime REQUIRED)
find_package(KPim6AkonadiMime REQUIRED)
find_package(KPim6MailTransport REQUIRED)
find_package(KPim6IdentityManagementCore REQUIRED)
find_package(KPim6IMAP REQUIRED)
find_package(KPim6SMTP REQUIRED)
find_package(KF6Config REQUIRED)
find_package(KF6Contacts REQUIRED)
find_package(KPim6AkonadiContactCore REQUIRED)
find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)
# After protobuf: its package config loads protobuf too.
find_package(libphonenumber CONFIG REQUIRED)

add_subdirectory(src)

option(BUILD_TESTING "Build the tests (scripts/test.sh)" OFF)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
