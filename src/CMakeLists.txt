# C++ code generated from the gRPC API (proto/e39pim_api/v1).
set(PROTO_DIR ${PROJECT_SOURCE_DIR}/proto)
set(GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(GLOB PROTO_FILES CONFIGURE_DEPENDS ${PROTO_DIR}/e39pim_api/v1/*.proto)
file(MAKE_DIRECTORY ${GEN_DIR})

add_library(e39pim_api STATIC ${PROTO_FILES})
target_link_libraries(e39pim_api PUBLIC protobuf::libprotobuf gRPC::grpc++)
target_include_directories(e39pim_api PUBLIC ${GEN_DIR})
protobuf_generate(TARGET e39pim_api LANGUAGE cpp
    IMPORT_DIRS ${PROTO_DIR} PROTOC_OUT_DIR ${GEN_DIR})
protobuf_generate(TARGET e39pim_api LANGUAGE grpc
    GENERATE_EXTENSIONS .grpc.pb.h .grpc.pb.cc
    PLUGIN "protoc-gen-grpc=\$<TARGET_FILE:gRPC::grpc_cpp_plugin>"
    IMPORT_DIRS ${PROTO_DIR} PROTOC_OUT_DIR ${GEN_DIR})

# Everything but main(), shared with the tests.
add_library(e39pim_core STATIC
    accountservice.cpp
    akonadiutil.cpp
    authservice.cpp
    calendarcache.cpp
    calendarservice.cpp
    calendarstore.cpp
    contacts.cpp
    contactservice.cpp
    contactstore.cpp
    googlelogin.cpp
    grpcserver.cpp
    incidenceedit.cpp
    localstorage.cpp
    mailaccounts.cpp
    maildiscovery.cpp
    mailservice.cpp
    mailstore.cpp
    mailtext.cpp
    occurrences.cpp
    phonenumbers.cpp
    resources.cpp
    secrets.cpp
    statusservice.cpp
    todoservice.cpp
)
target_include_directories(e39pim_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(e39pim_core
    PUBLIC
        QT_NO_KEYWORDS  # Qt's signals/slots macros clash with gRPC/abseil headers
    PRIVATE
        E39PIM_VERSION="${E39PIM_VERSION}"
        E39PIM_KDE_GEAR_VERSION="${E39PIM_KDE_GEAR_VERSION}"
)
target_link_libraries(e39pim_core PUBLIC
    e39pim_api
    gRPC::grpc++_reflection
    Qt6::Core Qt6::Gui Qt6::DBus Qt6::Network Qt6::Sql
    KF6::CoreAddons
    KF6::CalendarCore
    KPim6::CalendarUtils
    KPim6::AkonadiCore
    KPim6::GAPICore
    KPim6::GAPICalendar
    KPim6::GAPITasks
    Qt6Keychain::Qt6Keychain
    KPim6::Mime
    KPim6::AkonadiMime
    KPim6::MailTransport
    KPim6::IdentityManagementCore
    KPim6::IMAP
    KPim6::SMTP
    KF6::ConfigCore
    KF6::Contacts
    KPim6::AkonadiContactCore
    libphonenumber::phonenumber-shared
)

add_executable(e39pim-bridge main.cpp)
target_compile_definitions(e39pim-bridge PRIVATE E39PIM_VERSION="${E39PIM_VERSION}")
target_link_libraries(e39pim-bridge PRIVATE e39pim_core)
install(TARGETS e39pim-bridge RUNTIME DESTINATION bin)
