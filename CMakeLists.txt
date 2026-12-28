cmake_minimum_required(VERSION 3.16)

# Single source of truth for the version is the top entry of debian/changelog, which
# Debian requires anyway. It is what the UI and the log show (TIBACKUP_VERSION) and is
# independent of the version of tiBackupLib.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/debian/changelog" _version REGEX "^[a-z0-9.+-]+ \\([0-9]")
if(NOT _version MATCHES "^[a-z0-9.+-]+ \\(([0-9]+(\\.[0-9]+)*)")
    message(FATAL_ERROR "No version found in debian/changelog")
endif()
project(tiBackup VERSION ${CMAKE_MATCH_1} LANGUAGES CXX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS debian/changelog)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Two programs: the root daemon (tiBackup) and the unprivileged process that serves
# its web UI on the network (tibackup-web). HttpServer + WebSockets are only linked
# into the latter; both talk over a local socket (ipc/).
# Concurrent lets the blocking PBS/SSH API handlers run off the main event loop
# (QtConcurrent::run -> QFuture<QHttpServerResponse>); it ships inside qt6-base-dev.
find_package(Qt6 REQUIRED COMPONENTS Core Network HttpServer WebSockets Concurrent)

qt_standard_project_setup()

qt_add_executable(tiBackup
    main.cpp
    logging.cpp
    logging.h
    diskmain.cpp
    diskmain.h
    diskwatcher.cpp
    diskwatcher.h

    # --- web UI backend: API, auth and live events, served over a local socket ---
    ipc/frame.cpp
    ipc/frame.h
    webserver/ipcserver.cpp
    webserver/ipcserver.h
    webserver/apitypes.h
    webserver/apidispatcher.cpp
    webserver/apidispatcher.h
    webserver/apirouter.cpp
    webserver/apirouter.h
    webserver/eventhub.cpp
    webserver/eventhub.h
    webserver/jsonmap.cpp
    webserver/jsonmap.h
    webserver/auth/passwordhash.cpp
    webserver/auth/passwordhash.h
    webserver/auth/sessionstore.cpp
    webserver/auth/sessionstore.h
    webserver/auth/setupcode.cpp
    webserver/auth/setupcode.h
    webserver/webconfig.cpp
    webserver/webconfig.h
)

target_include_directories(tiBackup PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# tiBackupLib: prefer the installed/exported CMake package (CI build-check installs it
# to a prefix and sets CMAKE_PREFIX_PATH). Fall back to building the sibling source tree
# in-tree, so local development needs no separate install step.
find_package(tiBackupLib CONFIG QUIET)
if(NOT tiBackupLib_FOUND)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tiBackupLib/CMakeLists.txt")
        message(STATUS "tiBackupLib package not found - building sibling source tree ../tiBackupLib")
        add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../tiBackupLib ${CMAKE_BINARY_DIR}/tiBackupLib-build)
    else()
        message(FATAL_ERROR "tiBackupLib not found. Install the tibackuplib-dev package, set "
            "CMAKE_PREFIX_PATH to an install prefix, or place the tiBackupLib source tree next to this project.")
    endif()
endif()

target_compile_options(tiBackup PRIVATE
    $<$<CONFIG:Debug>:-pipe>
    $<$<CONFIG:Release>:-pipe;-O2>
)

target_compile_definitions(tiBackup PRIVATE TIBACKUP_VERSION="${PROJECT_VERSION}")
target_link_libraries(tiBackup PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::Concurrent
    tiBackupLib::tiBackupLib
)

install(TARGETS tiBackup
    RUNTIME DESTINATION /usr/bin
)

# ---- Unprivileged web front end ----------------------------------------------
# Deliberately not linked against tiBackupLib: it must work without any access to
# the configuration or the backup engine.
qt_add_executable(tibackup-web
    ipc/frame.cpp
    ipc/frame.h
    webui/main.cpp
    webui/backendclient.cpp
    webui/backendclient.h
    webui/webfrontend.cpp
    webui/webfrontend.h
)
target_include_directories(tibackup-web PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(tibackup-web PRIVATE
    $<$<CONFIG:Debug>:-pipe>
    $<$<CONFIG:Release>:-pipe;-O2>
)
target_link_libraries(tibackup-web PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::HttpServer
    Qt6::WebSockets
)
install(TARGETS tibackup-web
    RUNTIME DESTINATION /usr/lib/tibackup
)

# ---- Unit tests (opt-in: -DBUILD_TESTING=ON) --------------------------------
# Regression coverage for the Prio-1 fixes (config value-semantics/threading,
# PBS TLS fingerprint helpers, password hashing). Off by default so normal /
# packaging builds are unaffected. Run under a sanitizer to catch the UAF class:
#   cmake -B build -DBUILD_TESTING=ON -DCMAKE_CXX_FLAGS="-fsanitize=address" && ctest
option(BUILD_TESTING "Build tiBackup unit tests" OFF)
if(BUILD_TESTING)
    enable_testing()
    find_package(Qt6 REQUIRED COMPONENTS Test)

    qt_add_executable(tst_prio1
        tests/tst_prio1.cpp
        # passwordhash lives in the daemon (not the lib), so compile it in directly.
        webserver/auth/passwordhash.cpp
        webserver/auth/passwordhash.h
        webserver/auth/setupcode.cpp
        webserver/auth/setupcode.h
    )
    target_include_directories(tst_prio1 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(tst_prio1 PRIVATE
        Qt6::Core
        Qt6::Network
        Qt6::Test
        tiBackupLib::tiBackupLib
    )
    add_test(NAME tst_prio1 COMMAND tst_prio1)

    # Boundary between the web process and the root daemon: framing, routing,
    # session handling and the socket server's checks.
    qt_add_executable(tst_webipc
        tests/tst_webipc.cpp
        logging.cpp
        logging.h
        ipc/frame.cpp
        ipc/frame.h
        webserver/ipcserver.cpp
        webserver/ipcserver.h
        webserver/apidispatcher.cpp
        webserver/apidispatcher.h
        webserver/apirouter.cpp
        webserver/apirouter.h
        webserver/eventhub.cpp
        webserver/eventhub.h
        webserver/jsonmap.cpp
        webserver/jsonmap.h
        webserver/auth/passwordhash.cpp
        webserver/auth/passwordhash.h
        webserver/auth/sessionstore.cpp
        webserver/auth/sessionstore.h
        webserver/auth/setupcode.cpp
        webserver/auth/setupcode.h
        webserver/webconfig.cpp
        webserver/webconfig.h
    )
    target_include_directories(tst_webipc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(tst_webipc PRIVATE TIBACKUP_VERSION="${PROJECT_VERSION}")
    target_link_libraries(tst_webipc PRIVATE
        Qt6::Core
        Qt6::Network
        Qt6::Concurrent
        Qt6::Test
        tiBackupLib::tiBackupLib
    )
    add_test(NAME tst_webipc COMMAND tst_webipc)

    # Which backup may run when.
    qt_add_executable(tst_backupqueue tests/tst_backupqueue.cpp)
    target_link_libraries(tst_backupqueue PRIVATE Qt6::Core Qt6::Test tiBackupLib::tiBackupLib)
    add_test(NAME tst_backupqueue COMMAND tst_backupqueue)

    # A backup run from start to notification mail, with stand-ins for the tools.
    # The mailer has its own test because it waits for real timeouts (~30 s).
    foreach(_t tst_backupjob tst_mailer)
        qt_add_executable(${_t} tests/${_t}.cpp tests/mocksmtp.h)
        target_link_libraries(${_t} PRIVATE
            Qt6::Core
            Qt6::Network
            Qt6::Test
            tiBackupLib::tiBackupLib
        )
        add_test(NAME ${_t} COMMAND ${_t})
    endforeach()
endif()
