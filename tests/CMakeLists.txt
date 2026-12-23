find_package(Qt6 REQUIRED COMPONENTS Test)
include(ECMAddTests)

set(TESTDATA ${PROJECT_SOURCE_DIR}/testdata)

# Plain unit tests (no Akonadi).
ecm_add_test(occurrences_test.cpp
    TEST_NAME occurrences_test
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(occurrences_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

ecm_add_test(incidenceedit_test.cpp
    TEST_NAME incidenceedit_test
    LINK_LIBRARIES e39pim_core Qt6::Test
)

ecm_add_test(mailtext_test.cpp
    TEST_NAME mailtext_test
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(mailtext_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

ecm_add_test(contacts_test.cpp
    TEST_NAME contacts_test
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(contacts_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

ecm_add_test(maildiscovery_test.cpp
    TEST_NAME maildiscovery_test
    LINK_LIBRARIES e39pim_core Qt6::Test
)

ecm_add_test(localstorage_test.cpp
    TEST_NAME localstorage_test
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Sql
)

ecm_add_test(readonly_cli_test.cpp
    TEST_NAME readonly_cli_test
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Network
)
target_compile_definitions(readonly_cli_test PRIVATE E39PIM_BRIDGE_BIN="$<TARGET_FILE:e39pim-bridge>")
add_dependencies(readonly_cli_test e39pim-bridge)

# Checks the patched KCalendarCore (container/patches) is the one in use.
ecm_add_test(vtimezone_test.cpp
    TEST_NAME vtimezone_test
    LINK_LIBRARIES KF6::CalendarCore Qt6::Test
)

# Tests against an isolated Akonadi: akonaditest starts a private D-Bus and
# Akonadi (environment: unittestenv/config.xml) and runs the test in it.
# CTest name: akonadi-sqlite-<name>. From KPimAkonadiMacros.cmake (comes
# with find_package(KPim6Akonadi)).
set(AKONADI_RUN_MYSQL_ISOLATED_TESTS FALSE)
set(AKONADI_RUN_PGSQL_ISOLATED_TESTS FALSE)
add_akonadi_isolated_test(
    SOURCE calendarservice_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(calendarservice_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

add_akonadi_isolated_test(
    SOURCE writes_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(writes_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

# Needs the password store (gnome-keyring, D-Bus activated) and radicale:
# both in the test image (scripts/test.sh).
find_package(Qt6 REQUIRED COMPONENTS Network)
add_akonadi_isolated_test(
    SOURCE accounts_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Network
)
target_compile_definitions(accounts_test PRIVATE E39PIM_TESTDATA="${TESTDATA}" E39PIM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# Needs aiosmtpd (test image) for sending.
add_akonadi_isolated_test(
    SOURCE mail_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Network
)
target_compile_definitions(mail_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

add_akonadi_isolated_test(
    SOURCE contactservice_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Gui
)
target_compile_definitions(contactservice_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")

# Needs dovecot and aiosmtpd (test image), and the password store.
add_akonadi_isolated_test(
    SOURCE mailaccounts_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test Qt6::Network
)
target_compile_definitions(mailaccounts_test PRIVATE E39PIM_TESTDATA="${TESTDATA}" E39PIM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

add_akonadi_isolated_test(
    SOURCE readonly_test.cpp
    BACKENDS sqlite
    LINK_LIBRARIES e39pim_core Qt6::Test
)
target_compile_definitions(readonly_test PRIVATE E39PIM_TESTDATA="${TESTDATA}")
