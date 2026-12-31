set(kfsw_services_sources
    src/command/authority.c
    src/boot.c
    src/boot_diagnostics.c
    src/log.c
)

if(CONFIG_KFSW_WARM)
    list(APPEND kfsw_services_sources src/warm/warm.c src/warm/warm_wire.c src/warm/warm_window.c)
endif()
if(CONFIG_KFSW_WARM_CSP)
    list(APPEND kfsw_services_sources src/warm/warm_csp.c)
endif()

if(CONFIG_KFSW_LOG_HISTORY)
    list(APPEND kfsw_services_sources src/log_history.c)
endif()
if(CONFIG_KFSW_LOG_REMOTE)
    list(APPEND kfsw_services_sources src/log_remote.c)
endif()

# Atomic snapshot writes and whole-file reads, shared by parameters, housekeeping and table dumps.
if(CONFIG_KFSW_STORAGE OR CONFIG_KFSW_PARAM_PERSISTENCE OR CONFIG_KFSW_HK_PERSISTENCE OR CONFIG_KFSW_TABLE)
    list(APPEND kfsw_services_sources src/snapshot_file.c)
endif()

if(CONFIG_KFSW_STORAGE AND CONFIG_KFSW_COMMAND)
    list(APPEND kfsw_services_sources src/storage_commands.c)
endif()

if(CONFIG_KFSW_PARAM)
    list(APPEND kfsw_services_sources src/boot-parameters/boot_table.c)
endif()

if(CONFIG_KFSW_BOOT_STORE)
    list(APPEND kfsw_services_sources src/boot_budget.c)
endif()

if(CONFIG_KFSW_CSP)
    list(APPEND kfsw_services_sources src/csp_ports.c)
endif()

if(NOT CONFIG_KFSW_NODE_PIN MATCHES "^[0-9][0-9][0-9][0-9]$" OR CONFIG_KFSW_NODE_PIN STREQUAL "0000")
    message(FATAL_ERROR "CONFIG_KFSW_NODE_PIN must be four digits and not 0000")
endif()
if(CONFIG_KFSW_NODE_PIN STREQUAL "1234" AND NOT CONFIG_ZTEST)
    message(WARNING "The PIN of this node is the default 1234. Set your own with "
        "CONFIG_KFSW_NODE_PIN, the same in the flight image and in Golden.")
endif()

# Image version from git describe of the k-fsw repository. The fallback keeps
# a source tarball buildable.
zephyr_get(KFSW_IMAGE_VERSION SYSBUILD LOCAL)
if(NOT DEFINED KFSW_IMAGE_VERSION)
    find_package(Git QUIET)
    set(KFSW_IMAGE_VERSION "unknown")
    if(GIT_FOUND)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
            WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../k-fsw"
            OUTPUT_VARIABLE kfsw_git_describe
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE kfsw_git_result
        )
        if(kfsw_git_result EQUAL 0 AND kfsw_git_describe)
            set(KFSW_IMAGE_VERSION "${kfsw_git_describe}")
        endif()

        # Reconfigure when HEAD or the branch it points to moves, so incremental
        # builds report the current commit.
        set(kfsw_git_dir "${CMAKE_CURRENT_LIST_DIR}/../k-fsw/.git")
        if(EXISTS "${kfsw_git_dir}/HEAD")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                "${kfsw_git_dir}/HEAD")
            file(READ "${kfsw_git_dir}/HEAD" kfsw_git_head)
            string(STRIP "${kfsw_git_head}" kfsw_git_head)
            if(kfsw_git_head MATCHES "^ref: (.+)$")
                set(kfsw_git_ref "${kfsw_git_dir}/${CMAKE_MATCH_1}")
                if(EXISTS "${kfsw_git_ref}")
                    set_property(DIRECTORY APPEND PROPERTY
                        CMAKE_CONFIGURE_DEPENDS "${kfsw_git_ref}")
                endif()
            endif()
        endif()
    endif()
endif()
zephyr_get(KFSW_RELEASE_SOURCE SYSBUILD LOCAL)
if(NOT KFSW_RELEASE_SOURCE)
    set(KFSW_RELEASE_SOURCE "development")
endif()
message(STATUS "K-FSW image version: ${KFSW_IMAGE_VERSION}")

if(CONFIG_KFSW_PARAM)
    list(APPEND kfsw_services_sources src/parameter/parameter.c)
    list(APPEND kfsw_services_sources src/parameter/parameter_value.c)
    list(APPEND kfsw_services_sources src/param-parameters/param_table.c)
    list(APPEND kfsw_services_sources src/parameter/param_wire.c)
    if(CONFIG_KFSW_PARAM_PERSISTENCE)
        list(APPEND kfsw_services_sources src/parameter/parameter_persistence.c)
    endif()
    if(CONFIG_KFSW_TABLE)
        list(APPEND kfsw_services_sources src/table/table.c)
        list(APPEND kfsw_services_sources src/table-parameters/table_parameters.c)
    endif()
endif()

if(CONFIG_KFSW_PARAM_CSP)
    set(KFSW_LIBPARAM_ROOT
        "${CMAKE_CURRENT_LIST_DIR}/third_party/libparam"
    )

    if(NOT EXISTS "${KFSW_LIBPARAM_ROOT}/LICENSE")
        message(FATAL_ERROR
            "libparam is missing; run 'west update libparam' from the workspace root"
        )
    endif()

    set(KFSW_LIBPARAM_GENERATED_INCLUDE
        "${CMAKE_CURRENT_BINARY_DIR}/generated/libparam"
    )
    file(MAKE_DIRECTORY "${KFSW_LIBPARAM_GENERATED_INCLUDE}")
    file(MAKE_DIRECTORY "${KFSW_LIBPARAM_GENERATED_INCLUDE}/mpack")
    configure_file(
        zephyr/libparam.h.in
        "${KFSW_LIBPARAM_GENERATED_INCLUDE}/libparam.h"
        @ONLY
    )
    configure_file(
        zephyr/mpack-config.h
        "${KFSW_LIBPARAM_GENERATED_INCLUDE}/mpack/mpack-config.h"
        COPYONLY
    )

    set(kfsw_libparam_sources
        src/parameter/libparam_compat.c
        src/parameter/libparam_print.c
        "${KFSW_LIBPARAM_ROOT}/src/mpack/mpack.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/list/param_list.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param_queue.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param_serializer.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param_server.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param_string.c"
        "${KFSW_LIBPARAM_ROOT}/src/param/param_wildcard.c"
        "${KFSW_LIBPARAM_ROOT}/src/vmem/vmem.c"
    )
    add_library(kfsw_libparam STATIC ${kfsw_libparam_sources})
    set_source_files_properties(${kfsw_libparam_sources}
        PROPERTIES COMPILE_OPTIONS "-Wno-double-promotion"
    )

    # Every mpack assertion carries its file name. Leave the folders out: they
    # differ between checkouts and take flash.
    target_compile_options(kfsw_libparam PRIVATE
        "-fmacro-prefix-map=${KFSW_LIBPARAM_ROOT}/src/mpack/="
        "-fmacro-prefix-map=${KFSW_LIBPARAM_ROOT}/include/mpack/="
    )

    # libparam prints diagnostics with printf. They are redirected to debug log
    # lines in src/parameter/libparam_print.c instead of editing the library.
    target_compile_options(kfsw_libparam
        PRIVATE -include "${CMAKE_CURRENT_LIST_DIR}/src/parameter/libparam_print.h"
    )

    target_include_directories(kfsw_libparam
        PUBLIC
            "${KFSW_LIBPARAM_GENERATED_INCLUDE}"
            "${KFSW_LIBPARAM_ROOT}/include"
        PRIVATE
            "${KFSW_LIBPARAM_ROOT}/src"
            "${CMAKE_CURRENT_LIST_DIR}/include"
    )

    target_compile_definitions(kfsw_libparam
        PRIVATE strlcpy=kfsw_libparam_strlcpy
    )

    target_link_libraries(kfsw_libparam
        PUBLIC
            csp
            zephyr_interface
    )

    zephyr_linker_sources(SECTIONS zephyr/libparam-sections.ld)
    list(APPEND kfsw_services_sources src/parameter/parameter_csp.c)
endif()

if(CONFIG_KFSW_FTP)
    list(APPEND kfsw_services_sources
        src/ftp/ftp_client.c
        src/ftp/ftp_link_csp.c
        src/ftp/ftp_protocol.c
        src/ftp/ftp_server.c
        src/ftp/ftp_state.c
        src/ftp/ftp_store.c
        src/ftp/ftp_transfer.c
    )
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/ftp-parameters/ftp_table.c)
    endif()
endif()

if(CONFIG_KFSW_EVENT)
    list(APPEND kfsw_services_sources src/event/event.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/event-parameters/event_table.c)
    endif()
endif()

if(CONFIG_KFSW_JOURNAL)
    list(APPEND kfsw_services_sources src/journal/journal.c src/journal/journal_store.c)
endif()

if(CONFIG_KFSW_HEALTH)
    list(APPEND kfsw_services_sources src/health/health.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/health-parameters/health_table.c)
    endif()
endif()

if(CONFIG_KFSW_GOLDEN)
    list(APPEND kfsw_services_sources src/golden/golden.c)
endif()

if(CONFIG_KFSW_GOLDEN_UPDATE)
    # Match the app signing key supplied by sysbuild. Only public bytes enter C.
    set(golden_key "${CONFIG_MCUBOOT_SIGNATURE_KEY_FILE}")
    if(CONFIG_ZTEST AND CONFIG_ARCH_POSIX)
        set(golden_key "${ZEPHYR_MCUBOOT_MODULE_DIR}/root-ec-p256.pem")
    endif()
    if(NOT EXISTS "${golden_key}")
        message(FATAL_ERROR "Golden update requires the MCUboot signing key")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${golden_key}")
    execute_process(COMMAND ${PYTHON_EXECUTABLE}
        "${CMAKE_CURRENT_LIST_DIR}/tools/golden-key.py" "${golden_key}"
        "${CMAKE_CURRENT_BINARY_DIR}/golden_key.h"
        RESULT_VARIABLE golden_key_result)
    if(NOT golden_key_result EQUAL 0)
        message(FATAL_ERROR "Cannot export Golden verification key")
    endif()
    list(APPEND kfsw_services_sources src/fwu/golden_update.c)
endif()

if(CONFIG_KFSW_FWU)
    list(APPEND kfsw_services_sources src/fwu/fwu.c)
    if(CONFIG_KFSW_FWU_FILES)
        list(APPEND kfsw_services_sources src/fwu/fwu_fs.c)
    endif()
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/fwu-parameters/fwu_table.c)
    endif()
    if(CONFIG_KFSW_FWU_LITE)
        list(APPEND kfsw_services_sources src/fwu/fwu_lite_protocol.c)
        if(CONFIG_KFSW_FWU_LITE_CSP)
            list(APPEND kfsw_services_sources
                src/fwu/fwu_lite_csp.c
                src/fwu/fwu_lite_client.c
            )
        endif()
    endif()
endif()

if(CONFIG_KFSW_COMMAND)
    list(APPEND kfsw_services_sources src/command/command.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/command-parameters/command_table.c)
    endif()
    if(CONFIG_KFSW_COMMAND_CSP)
        list(APPEND kfsw_services_sources src/command/command_csp.c)
    endif()
    if(CONFIG_KFSW_COMMAND_CSP OR CONFIG_KFSW_COMMAND_RETRY)
        list(APPEND kfsw_services_sources src/command/command_protocol.c)
    endif()
    if(CONFIG_KFSW_COMMAND_RETRY)
        list(APPEND kfsw_services_sources src/command/command_retry.c)
    endif()
endif()

if(CONFIG_KFSW_FBO)
    list(APPEND kfsw_services_sources src/fbo/fbo.c src/fbo/fbo_clock.c
         src/fbo/fbo_schedule.c src/fbo/fbo_commands.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/fbo-parameters/fbo_table.c)
    endif()
endif()

if(CONFIG_KFSW_SCRUB)
    list(APPEND kfsw_services_sources src/scrub/scrub.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/scrub-parameters/scrub_table.c)
    endif()
endif()

if(CONFIG_KFSW_RESMON)
    list(APPEND kfsw_services_sources src/resmon/resmon.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/resmon-parameters/resmon_table.c)
    endif()
endif()

if(CONFIG_KFSW_LIMITS)
    list(APPEND kfsw_services_sources
        src/limits/limits.c
        src/limits/limits_commands.c
        src/limits-parameters/limits_table.c
    )
endif()

if(CONFIG_KFSW_REMEXEC)
    list(APPEND kfsw_services_sources
        src/remexec/remexec.c
        src/remexec/remexec_csp.c
        src/remexec/remexec_protocol.c
    )
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/remexec-parameters/remexec_table.c)
    endif()
endif()

if(CONFIG_KFSW_GNDWDT)
    list(APPEND kfsw_services_sources src/gndwdt/gndwdt.c)
    if(CONFIG_KFSW_PARAM)
        list(APPEND kfsw_services_sources src/gndwdt-parameters/gndwdt_table.c)
    endif()
endif()

if(CONFIG_KFSW_HK)
    list(APPEND kfsw_services_sources
        src/hk/hk.c
        src/hk/hk_selection.c
        src/hk/hk_thread.c
    )
    list(APPEND kfsw_services_sources src/hk-parameters/hk_table.c)
    if(CONFIG_KFSW_PARAM_CSP)
        list(APPEND kfsw_services_sources src/hk/hk_remote.c)
    endif()
    if(CONFIG_KFSW_HK_CSP)
        list(APPEND kfsw_services_sources src/hk/hk_csp.c)
    endif()
    if(CONFIG_KFSW_HK_PERSISTENCE)
        list(APPEND kfsw_services_sources src/hk/hk_persist.c)
    endif()
    if(CONFIG_KFSW_HK_BEACON)
        list(APPEND kfsw_services_sources src/hk/hk_beacon.c)
    endif()
    if(CONFIG_KFSW_HK_STORE)
        list(APPEND kfsw_services_sources src/hk/hk_store.c)
        list(APPEND kfsw_services_sources src/hk/hk_reader.c)
    endif()
endif()

add_library(kfsw_services STATIC ${kfsw_services_sources})

add_library(kfsw::services ALIAS kfsw_services)

if(CONFIG_KFSW_GOLDEN OR CONFIG_KFSW_GOLDEN_UPDATE OR CONFIG_KFSW_FWU_FILES OR (CONFIG_BOOTLOADER_MCUBOOT AND CONFIG_MCUBOOT_IMG_MANAGER))
    target_link_libraries(kfsw_services PRIVATE MCUBOOT_BOOTUTIL)
endif()

target_include_directories(kfsw_services
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
    PUBLIC
        ${CMAKE_CURRENT_LIST_DIR}/include
)

# Record dependency revisions as well as the k-fsw image version.
find_package(Git QUIET)
set(kfsw_build_revisions "")
foreach(kfsw_repo "app=${CMAKE_CURRENT_LIST_DIR}/../k-fsw"
                  "plat=${CMAKE_CURRENT_LIST_DIR}/../kfsw-platform"
                  "svc=${CMAKE_CURRENT_LIST_DIR}"
                  "comms=${CMAKE_CURRENT_LIST_DIR}/../kfsw-comms"
                  "mod=${CMAKE_CURRENT_LIST_DIR}/../kfsw-modules"
                  "csp=${CMAKE_CURRENT_LIST_DIR}/../kfsw-comms/third_party/libcsp"
                  "param=${CMAKE_CURRENT_LIST_DIR}/third_party/libparam")
    string(REPLACE "=" ";" kfsw_repo_parts "${kfsw_repo}")
    list(GET kfsw_repo_parts 0 kfsw_repo_label)
    list(GET kfsw_repo_parts 1 kfsw_repo_path)
    set(kfsw_repo_revision "unknown")

    if(GIT_FOUND AND EXISTS "${kfsw_repo_path}/.git")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} rev-parse --short=8 HEAD
            WORKING_DIRECTORY "${kfsw_repo_path}"
            OUTPUT_VARIABLE kfsw_repo_head
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE kfsw_repo_result
        )
        if(kfsw_repo_result EQUAL 0 AND kfsw_repo_head)
            set(kfsw_repo_revision "${kfsw_repo_head}")

            # Mark repositories with uncommitted changes.
            execute_process(
                COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
                WORKING_DIRECTORY "${kfsw_repo_path}"
                OUTPUT_VARIABLE kfsw_repo_dirty
                ERROR_QUIET
            )
            if(NOT kfsw_repo_dirty STREQUAL "")
                string(APPEND kfsw_repo_revision "+")
            endif()
        endif()

        # Reconfigure when this repository moves. kfsw-comms already watches
        # libcsp, for csp info, and a second rule for one file breaks ninja.
        if(EXISTS "${kfsw_repo_path}/.git/HEAD" AND NOT kfsw_repo_label STREQUAL "csp")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                "${kfsw_repo_path}/.git/HEAD")
        endif()
    endif()

    if(kfsw_build_revisions STREQUAL "")
        set(kfsw_build_revisions "${kfsw_repo_label}:${kfsw_repo_revision}")
    else()
        string(APPEND kfsw_build_revisions " ${kfsw_repo_label}:${kfsw_repo_revision}")
    endif()
endforeach()
message(STATUS "K-FSW build revisions: ${kfsw_build_revisions}")

target_compile_definitions(kfsw_services
    PRIVATE
        KFSW_IMAGE_VERSION="${KFSW_IMAGE_VERSION}"
        KFSW_SOURCE_REVISION="${KFSW_RELEASE_SOURCE}"
        KFSW_BUILD_REVISIONS="${kfsw_build_revisions}"
)

target_link_libraries(kfsw_services
    PUBLIC
        kfsw::platform
        zephyr_interface
    PRIVATE
        kernel
)

if(CONFIG_KFSW_CSP)
    target_link_libraries(kfsw_services
        PRIVATE
            kfsw::comms
    )
endif()

if(CONFIG_KFSW_PARAM_CSP)
    target_include_directories(kfsw_services
        PRIVATE
            "${KFSW_LIBPARAM_ROOT}/src/param/list"
    )
    target_link_libraries(kfsw_services
        PRIVATE
            kfsw_libparam
    )
endif()
