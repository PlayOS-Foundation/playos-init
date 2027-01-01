# PlayOS Init — PID 1 Process Supervisor
#
# C99, musl-compatible, host-buildable for development and testing.
#
# Cross-compilation: use the Buildroot toolchain file:
#   cmake -B build -DCMAKE_TOOLCHAIN_FILE=$BR2_EXTERNAL/toolchain.cmake
#
# Host build:
#   cmake -B build && cmake --build build

cmake_minimum_required(VERSION 3.16)
project(playos-init C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(PLAYOS_STORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../playos-runtime/src"
    CACHE PATH "Path to playos-runtime shared store source")
set(PLAYOS_STORE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../playos-runtime/include"
    CACHE PATH "Path to playos-runtime include directory")

# ── Source files ────────────────────────────────────────────────────

set(PLAYOS_INIT_SOURCES
    src/main.c
    src/init.c
    src/mount.c
    src/cmdline.c
    src/logging.c
    src/supervisor.c
    src/shutdown.c
    src/suspend_util.c
    src/net_health.c
    src/ipc_handler.c
    src/audio_debug.c
    src/thermal.c
    src/hwpolicy.c
    src/removable.c
    src/perf_profile.c
    src/device_profile.c
    src/hwmon_names.c
    src/recovery.c
    src/sha256.c
    src/boot_slot.c
    src/boot_media.c
    src/update.c
    src/update_client.c
    src/update_policy.c
    src/version.c
    src/time_sync.c
    src/profile.c
    src/dev_env.c
    src/store_seed.c
    # Sprint 12 security sandbox
    src/security/sandbox.c
    src/security/landlock.c
    src/security/seccomp_filter.c
    src/security/manifest_verify.c
    src/security/ed25519.c
    src/security/sha512.c
    # IPC framing from playos-runtime (bundled copy)
    ipc/ipc_framing.c
    ipc/ipc_server.c
    ipc/ipc_client.c
    ipc/lifecycle_fd.c
    ${PLAYOS_STORE_DIR}/store.c
)

set(PLAYOS_INIT_HEADERS
    include/playos-init/init.h
    include/playos-init/mount.h
    include/playos-init/cmdline.h
    include/playos-init/supervisor.h
    include/playos-init/shutdown.h
    include/playos-init/suspend_util.h
    include/playos-init/net_health.h
    include/playos-init/thermal.h
    include/playos-init/hwpolicy.h
    include/playos-init/removable.h
    include/playos-init/perf_profile.h
    include/playos-init/device_profile.h
    include/playos-init/recovery.h
    include/playos-init/boot_slot.h
    include/playos-init/boot_media.h
    include/playos-init/update.h
    include/playos-init/sha256.h
    include/playos-init/security.h
    include/playos-init/time_sync.h
    include/playos-init/profile.h
    include/playos-init/dev_env.h
    include/playos-init/store_seed.h
)

# ── Executable ──────────────────────────────────────────────────────

add_executable(playos-init ${PLAYOS_INIT_SOURCES} ${PLAYOS_INIT_HEADERS})
target_include_directories(playos-init PRIVATE include ipc ${PLAYOS_STORE_INCLUDE_DIR})

# ── Compositor placeholder ─────────────────────────────────────────

add_executable(playos-compositor-placeholder tests/playos-compositor-placeholder.c)
target_compile_options(playos-compositor-placeholder PRIVATE -Wall -Wextra)
target_link_options(playos-compositor-placeholder PRIVATE -static)

# ── Game stub (for lifecycle testing) ──────────────────────────────

add_executable(playos-game-stub tests/playos-game-stub.c)
target_compile_options(playos-game-stub PRIVATE -Wall -Wextra)
target_link_options(playos-game-stub PRIVATE -static)

# ── On-device security self-test (launched as the game identity) ───

add_executable(playos-security-selftest tests/security_selftest.c)
target_include_directories(playos-security-selftest PRIVATE include)
target_compile_options(playos-security-selftest PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_options(playos-security-selftest PRIVATE -static)

# ── IPC test client (for QEMU integration tests) ───────────────────

add_executable(ipc-test-client
    tests/ipc_test_client.c
    ipc/ipc_framing.c
    ipc/ipc_client.c
    ipc/lifecycle_fd.c
)
target_include_directories(ipc-test-client PRIVATE include ipc)
target_compile_options(ipc-test-client PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_options(ipc-test-client PRIVATE -static)

# ── Desktop-hosted session host (Sprint 135; host build only) ──────

option(BUILD_SESSION "Build the host playos-session target" ON)
if(BUILD_SESSION AND NOT CMAKE_CROSSCOMPILING)
    add_executable(playos-session
        session/main.c
        session/handlers.c
        src/profile.c
        ipc/ipc_framing.c
        ipc/ipc_server.c
        ipc/lifecycle_fd.c
        ${PLAYOS_STORE_DIR}/store.c
    )
    target_include_directories(playos-session PRIVATE
        include ipc session ${PLAYOS_STORE_INCLUDE_DIR})
    target_compile_definitions(playos-session PRIVATE
        _POSIX_C_SOURCE=200809L
        _DEFAULT_SOURCE
    )
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(playos-session PRIVATE
            -Wall -Wextra -Wno-unused-parameter)
    endif()
endif()

# ── Compiler flags ──────────────────────────────────────────────────

target_compile_options(playos-init PRIVATE
    -Wall -Wextra -Wpedantic
    -Wno-unused-parameter
    -fno-stack-protector        # PID 1 in initramfs: no libssp
)

# ── Linker flags ────────────────────────────────────────────────────

target_link_options(playos-init PRIVATE
    -static                      # initramfs has no shared libs
    -Wl,-z,now                  # full RELRO
    -Wl,-z,noexecstack
)

# ── Install ─────────────────────────────────────────────────────────

install(TARGETS playos-init RUNTIME DESTINATION /)
install(TARGETS playos-compositor-placeholder RUNTIME DESTINATION /usr/bin)
install(TARGETS playos-game-stub RUNTIME DESTINATION /usr/bin)
install(TARGETS playos-security-selftest RUNTIME DESTINATION /usr/bin)
install(TARGETS ipc-test-client RUNTIME DESTINATION /usr/bin)

# ── Tests ───────────────────────────────────────────────────────────

option(BUILD_TESTS "Build host tests" ON)

if(BUILD_TESTS)
    enable_testing()

    # State initialization test
    add_executable(test_init_state
        tests/host/test_init_state.c
        src/init.c
    )
    target_include_directories(test_init_state PRIVATE include)
    target_compile_options(test_init_state PRIVATE -Wall -Wextra)
    add_test(NAME init_state COMMAND test_init_state)

    # S14-T10: firmware boot-medium detection (live USB vs fixed disk)
    add_executable(test_boot_media
        tests/host/test_boot_media.c
        src/boot_media.c
    )
    target_include_directories(test_boot_media PRIVATE include)
    target_compile_options(test_boot_media PRIVATE -Wall -Wextra)
    add_test(NAME boot_media COMMAND test_boot_media)

    # Sprint 13 T5: vendor-agnostic hwmon name classification
    add_executable(test_hwmon_names
        tests/host/test_hwmon_names.c
        src/hwmon_names.c
    )
    target_include_directories(test_hwmon_names PRIVATE include)
    target_compile_options(test_hwmon_names PRIVATE -Wall -Wextra)
    add_test(NAME hwmon_names COMMAND test_hwmon_names)

    # Sprint 96: performance profile EPP / platform_profile wire mapping
    add_executable(test_perf_profile
        tests/host/test_perf_profile.c
        src/perf_profile.c
    )
    target_include_directories(test_perf_profile PRIVATE include)
    target_compile_options(test_perf_profile PRIVATE -Wall -Wextra)
    add_test(NAME perf_profile COMMAND test_perf_profile)

    # Sprint 88: device profile identity/hash reader + fallback
    add_executable(test_device_profile
        tests/host/test_device_profile.c
        src/device_profile.c
        src/sha256.c
    )
    target_include_directories(test_device_profile PRIVATE include)
    target_compile_options(test_device_profile PRIVATE -Wall -Wextra)
    add_test(NAME device_profile COMMAND test_device_profile)

    # Sprint 47: SNTP maths and the status field list (ADR-0017)
    add_executable(test_time_sync
        tests/host/test_time_sync.c
        src/time_sync.c
    )
    target_include_directories(test_time_sync PRIVATE include)
    target_compile_options(test_time_sync PRIVATE -Wall -Wextra)
    add_test(NAME time_sync COMMAND test_time_sync)

    # S15-T7: kernel command-line parsing (playos.autostart)
    add_executable(test_suspend_util
        tests/host/test_suspend_util.c
        src/suspend_util.c
    )
    target_include_directories(test_suspend_util PRIVATE include)
    target_compile_options(test_suspend_util PRIVATE -Wall -Wextra)
    add_test(NAME suspend_util COMMAND test_suspend_util)

    # Sprint 97: post-resume network health probes
    add_executable(test_net_health
        tests/host/test_net_health.c
        src/net_health.c
    )
    target_include_directories(test_net_health PRIVATE include)
    target_compile_options(test_net_health PRIVATE -Wall -Wextra)
    add_test(NAME net_health COMMAND test_net_health)

    # Sprint 98: hardware policy validation/mapping/apply
    add_executable(test_hwpolicy
        tests/host/test_hwpolicy.c
        src/hwpolicy.c
    )
    target_include_directories(test_hwpolicy PRIVATE include)
    target_compile_options(test_hwpolicy PRIVATE -Wall -Wextra)
    add_test(NAME hwpolicy COMMAND test_hwpolicy)

    # Sprint 140: removable SD card scan/probe/mount-options/JSON.
    add_executable(test_storage
        tests/host/test_storage.c
        src/removable.c
    )
    target_include_directories(test_storage PRIVATE include ipc)
    target_compile_options(test_storage PRIVATE -Wall -Wextra)
    add_test(NAME storage COMMAND test_storage)

    add_executable(test_cmdline
        tests/host/test_cmdline.c
        src/cmdline.c
    )
    target_include_directories(test_cmdline PRIVATE include)
    target_compile_options(test_cmdline PRIVATE -Wall -Wextra)
    add_test(NAME cmdline COMMAND test_cmdline)

    # Boot slot + update verification/apply test. The test provides its own
    # playos_find_partition_by_label() seam, so mount.c is intentionally not
    # linked here.
    add_executable(test_boot_slot
        tests/host/test_boot_slot.c
        src/boot_slot.c
        src/update.c
        src/sha256.c
        src/logging.c
        # v3 verification (S23.1) is Ed25519 over the header
        src/security/ed25519.c
        src/security/sha512.c
    )
    target_include_directories(test_boot_slot PRIVATE include)
    target_compile_options(test_boot_slot PRIVATE -Wall -Wextra)
    add_test(NAME boot_slot COMMAND test_boot_slot)

    # S23.1: playosb-3 verification (signature over the header, payload hashes)
    add_executable(test_update_v3
        tests/host/test_update_v3.c
        src/update.c
        src/boot_slot.c
        src/sha256.c
        src/security/ed25519.c
        src/security/sha512.c
    )
    target_include_directories(test_update_v3 PRIVATE include)
    target_compile_options(test_update_v3 PRIVATE -Wall -Wextra)
    add_test(NAME update_v3 COMMAND test_update_v3)

    # S23.3: version ordering used by the update policy
    add_executable(test_version
        tests/host/test_version.c
        src/version.c
    )
    target_include_directories(test_version PRIVATE include)
    target_compile_options(test_version PRIVATE -Wall -Wextra)
    add_test(NAME version COMMAND test_version)

    # S23.3: helper error reason mapping and check retry policy
    add_executable(test_update_policy
        tests/host/test_update_policy.c
        src/update_policy.c
    )
    target_include_directories(test_update_policy PRIVATE include)
    target_compile_options(test_update_policy PRIVATE -Wall -Wextra)
    add_test(NAME update_policy COMMAND test_update_policy)

    # Sprint 62: dev-companion metrics env gating
    add_executable(test_dev_env
        tests/host/test_dev_env.c
        src/dev_env.c
    )
    target_include_directories(test_dev_env PRIVATE include)
    target_compile_options(test_dev_env PRIVATE -Wall -Wextra)
    add_test(NAME dev_env COMMAND test_dev_env)

    # Sprint 21: local user profile registry, migration and guest wipe
    add_executable(test_profiles
        tests/host/test_profiles.c
        src/profile.c
    src/dev_env.c
        ${PLAYOS_STORE_DIR}/store.c
    )
    target_include_directories(test_profiles PRIVATE include ${PLAYOS_STORE_INCLUDE_DIR})
    target_compile_options(test_profiles PRIVATE -Wall -Wextra)
    add_test(NAME profiles COMMAND test_profiles)

    # Sprint 24: default store seed helper (create-only, never overwrite)
    add_executable(test_store_seed
        tests/host/test_store_seed.c
        src/store_seed.c
    )
    target_include_directories(test_store_seed PRIVATE include)
    target_compile_options(test_store_seed PRIVATE -Wall -Wextra)
    add_test(NAME store_seed COMMAND test_store_seed)

    # Sprint 12 security tests (seccomp/Landlock run in forked children).
    add_executable(test_security
        tests/host/test_security.c
        src/security/sandbox.c
        src/security/landlock.c
        src/security/seccomp_filter.c
        src/security/manifest_verify.c
        src/security/ed25519.c
        src/security/sha512.c
    )
    target_include_directories(test_security PRIVATE include src/security)
    target_compile_options(test_security PRIVATE -Wall -Wextra)
    add_test(NAME security COMMAND test_security)

    # Sprint 135: playos-session host integration test (fake compositor/shell
    # clients; game is a shell script recording its env and exiting 0).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND BUILD_SESSION AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME session
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/host/test_session.py
                    $<TARGET_FILE:playos-session>)
    endif()
endif()
