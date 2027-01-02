# Built by ESP-IDF (this directory used as a component): register the mcu-profile
# core and stop; the normal project below is for host builds.
if(ESP_PLATFORM)
    set(RNC_ROOT "${CMAKE_CURRENT_LIST_DIR}")
    include("${CMAKE_CURRENT_LIST_DIR}/mcu/esp-idf/reticulum_c.cmake")
    return()
endif()
cmake_minimum_required(VERSION 3.16)
project(reticulum_c VERSION 0.11.0 LANGUAGES C)
set(RNC_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(RNC_TOP_LEVEL ON)
    include(CTest)
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
# Crypto backend for the protocol core: "openssl" (default) or "portable" (no OpenSSL,
# Monocypher plus built-in SHA-256/HMAC/HKDF/AES; for microcontrollers).
set(RNC_CRYPTO "openssl" CACHE STRING "Crypto backend: openssl or portable")
set_property(CACHE RNC_CRYPTO PROPERTY STRINGS openssl portable)
if(NOT RNC_CRYPTO STREQUAL "openssl" AND NOT RNC_CRYPTO STREQUAL "portable")
    message(FATAL_ERROR "RNC_CRYPTO must be openssl or portable (got '${RNC_CRYPTO}')")
endif()
# Capacity profile: "" (host defaults) or "mcu" (include/reticulum_c/rnc_profile_mcu.h).
set(RNC_PROFILE "" CACHE STRING "Capacity profile: empty (host) or mcu")
set_property(CACHE RNC_PROFILE PROPERTY STRINGS "" mcu)
if(RNC_CRYPTO STREQUAL "openssl")
    find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
else()
    # The portable library never links OpenSSL. The POSIX host, examples and most
    # tests still use it, so they are built only when OpenSSL happens to be present.
    find_package(OpenSSL 3.0 COMPONENTS Crypto)
endif()
if(OPENSSL_FOUND)
    set(RNC_HAVE_OPENSSL ON)
else()
    set(RNC_HAVE_OPENSSL OFF)
endif()
option(RNC_SANITIZERS "Enable address and undefined-behavior sanitizers" OFF)
# The POSIX host and its tools are host programs sized for the default profile
# (the rngit page server alone registers 17 request paths); they are off by default
# with -DRNC_PROFILE=mcu.
set(RNC_HOST_DEFAULT ${RNC_TOP_LEVEL})
if(RNC_PROFILE STREQUAL "mcu")
    set(RNC_HOST_DEFAULT OFF)
endif()
option(RNC_BUILD_EXAMPLES "Build the generic POSIX C text peer" ${RNC_HOST_DEFAULT})
option(RNC_INTEROP_TESTS "Run against a pinned external RNS 1.6.2 checkout" OFF)
set(RNC_REFERENCE_DIR "" CACHE PATH "Pinned RNS 1.6.2 reference checkout")
set(RNC_INTEROP_PYTHONPATH "" CACHE STRING "Extra Python module paths for the external oracle")
# bz2 is off by default with the mcu profile (no decompression buffers, no libbz2).
set(RNC_COMPRESSION_DEFAULT ON)
if(RNC_PROFILE STREQUAL "mcu")
    set(RNC_COMPRESSION_DEFAULT OFF)
endif()
option(RNC_COMPRESSION "Enable bounded BZip2 Resource/Buffer compression" ${RNC_COMPRESSION_DEFAULT})
if(RNC_COMPRESSION)
    find_package(BZip2 REQUIRED)
endif()
add_library(reticulum_c src/crypto.c src/crypto_${RNC_CRYPTO}.c src/packet.c src/framing.c src/announce.c
    src/link.c src/channel.c src/node.c src/ifac.c src/ratchet.c src/group.c
    src/stream.c src/resource.c src/service.c src/ipc.c src/responder.c src/requester.c src/transfer.c src/stamp.c src/netstamp.c src/discovery.c src/log.c src/i2p.c)
if(RNC_COMPRESSION)
    target_compile_definitions(reticulum_c PRIVATE RNC_HAVE_BZIP2=1)
    target_link_libraries(reticulum_c PRIVATE BZip2::BZip2)
endif()
add_library(reticulum_c::reticulum_c ALIAS reticulum_c)
target_include_directories(reticulum_c PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
if(RNC_CRYPTO STREQUAL "openssl")
    target_link_libraries(reticulum_c PRIVATE OpenSSL::Crypto)
else()
    target_sources(reticulum_c PRIVATE
        src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c)
    # Vendored code is compiled as shipped, without this project's -Werror set.
    set_source_files_properties(src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c PROPERTIES COMPILE_OPTIONS "-w")
    target_compile_definitions(reticulum_c PRIVATE RNC_CRYPTO_PORTABLE=1)
    # MD5/SHA-384/SHA3 HMAC exist only so the host RPC handshake can answer any
    # digest Python's multiprocessing names; firmware without RPC can drop them.
    option(RNC_PORTABLE_RPC_DIGESTS "Portable backend: include MD5/SHA-384/SHA3 HMAC for the RPC handshake" ON)
    if(NOT RNC_PORTABLE_RPC_DIGESTS)
        target_compile_definitions(reticulum_c PRIVATE RNC_PORTABLE_NO_RPC_DIGESTS=1)
    endif()
endif()
if(RNC_PROFILE STREQUAL "mcu")
    # Public: the capacity constants shape public structs, so consumers need them too.
    target_compile_definitions(reticulum_c PUBLIC RNC_PROFILE_MCU=1)
elseif(NOT RNC_PROFILE STREQUAL "")
    message(FATAL_ERROR "RNC_PROFILE must be empty or mcu (got '${RNC_PROFILE}')")
endif()
target_compile_features(reticulum_c PUBLIC c_std_11)
set_target_properties(reticulum_c PROPERTIES C_EXTENSIONS OFF VERSION ${PROJECT_VERSION} SOVERSION 4)
if(MSVC)
    target_compile_options(reticulum_c PRIVATE /W4 /WX)
else()
    target_compile_options(reticulum_c PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(RNC_SANITIZERS AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(reticulum_c PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(reticulum_c PUBLIC -fsanitize=address,undefined)
endif()
install(TARGETS reticulum_c EXPORT reticulum_cTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES LICENSE PROVENANCE.md DESTINATION ${CMAKE_INSTALL_DATADIR}/reticulum_c)
install(EXPORT reticulum_cTargets NAMESPACE reticulum_c:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reticulum_c)
configure_package_config_file(cmake/reticulum_cConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/reticulum_cConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reticulum_c)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/reticulum_cConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/reticulum_cConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/reticulum_cConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reticulum_c)
if(BUILD_TESTING)
    add_executable(test_crypto_backend tests/test_crypto_backend.c)
    target_link_libraries(test_crypto_backend PRIVATE reticulum_c)
    add_test(NAME reticulum_crypto_backend_kat COMMAND test_crypto_backend)
    if(RNC_HAVE_OPENSSL)
        # Both backends side by side (distinct symbol prefixes), no reticulum_c library.
        add_executable(test_crypto_differential tests/test_crypto_differential.c
            tests/be_openssl_prefixed.c tests/be_portable_prefixed.c
            src/third_party/monocypher/monocypher.c src/third_party/monocypher/monocypher-ed25519.c)
        target_include_directories(test_crypto_differential PRIVATE src/third_party/monocypher)
        set_source_files_properties(src/third_party/monocypher/monocypher.c
            src/third_party/monocypher/monocypher-ed25519.c PROPERTIES COMPILE_OPTIONS "-w")
        target_link_libraries(test_crypto_differential PRIVATE OpenSSL::Crypto)
        add_test(NAME reticulum_crypto_differential COMMAND test_crypto_differential)
    endif()
    if(UNIX AND NOT APPLE)
        # Memory footprint report: sizeof the big structs and the heap one node, a
        # responder and two active links use (counting malloc via linker --wrap).
        add_executable(footprint tests/footprint.c)
        target_link_libraries(footprint PRIVATE reticulum_c)
        target_include_directories(footprint PRIVATE src)
        target_link_options(footprint PRIVATE
            -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free)
        if(RNC_PROFILE STREQUAL "mcu")
            # Budget for node + destinations + responder + 2 active links.
            add_test(NAME reticulum_footprint_mcu COMMAND footprint 98304)
        endif()
    endif()
    add_executable(test_node tests/test_node.c)
    target_link_libraries(test_node PRIVATE reticulum_c)
    foreach(case paths routing mesh discovery guards state local local_pr destinations destination_data request_path_options hops_to announce_hop_limit announce_oversize path_request_hop_limit state_hop_limit state_oversize full_reverse full_links link_hops full_requests full_open_requests full_queue replayed_data held_removed internal_full_events announce_same_second announce_deferred_full gravity drops accepts_links input_class event_source future_announce ingress_state hop_filter type_filter interface_away)
        add_test(NAME reticulum_node_${case} COMMAND test_node ${case})
    endforeach()
    add_executable(test_receipt tests/test_receipt.c)
    target_link_libraries(test_receipt PRIVATE reticulum_c)
    foreach(case prove_all timeout prove_app forged status recycle default_timeout explicit_proof send_single send_single_ratchet)
        add_test(NAME reticulum_receipt_${case} COMMAND test_receipt ${case})
    endforeach()
    add_executable(test_i2p tests/test_i2p.c)
    target_link_libraries(test_i2p PRIVATE reticulum_c)
    add_test(NAME reticulum_i2p COMMAND test_i2p)
    add_executable(test_policy tests/test_policy.c)
    target_link_libraries(test_policy PRIVATE reticulum_c)
    foreach(case modes expiry cap invalid)
        add_test(NAME reticulum_policy_${case} COMMAND test_policy ${case})
    endforeach()
    add_executable(test_announce tests/test_announce.c)
    target_link_libraries(test_announce PRIVATE reticulum_c)
    foreach(case retry ingress_removed heard_twice heard_once passed_on local_client rate access_point internal_mode internal_no_cap path_response_grace response_cancelled)
        add_test(NAME reticulum_announce_${case} COMMAND test_announce ${case})
    endforeach()
    add_executable(test_route_eviction tests/test_route_eviction.c)
    target_link_libraries(test_route_eviction PRIVATE reticulum_c)
    foreach(case evict_lru slow_routes_stay fast_cannot_evict slow_evicts_fast queue_closer_wins queue_dedup)
        add_test(NAME reticulum_route_eviction_${case} COMMAND test_route_eviction ${case})
    endforeach()
    add_executable(test_ingress tests/test_ingress.c)
    target_link_libraries(test_ingress PRIVATE reticulum_c)
    foreach(case burst_hold disabled known_exempt search_modes search_targets search_cap search_queued search_answer pr_burst egress)
        add_test(NAME reticulum_ingress_${case} COMMAND test_ingress ${case})
    endforeach()
    add_executable(test_recall tests/test_recall.c)
    target_link_libraries(test_recall PRIVATE reticulum_c)
    foreach(case recall refresh bounded persistence aspect)
        add_test(NAME reticulum_recall_${case} COMMAND test_recall ${case})
    endforeach()
    add_executable(test_blackhole tests/test_blackhole.c)
    target_link_libraries(test_blackhole PRIVATE reticulum_c)
    foreach(case announces paths bounds expiry persistence reference_file merge)
        add_test(NAME reticulum_blackhole_${case} COMMAND test_blackhole ${case})
    endforeach()
    add_executable(test_responder tests/test_responder.c)
    target_link_libraries(test_responder PRIVATE reticulum_c)
    foreach(case echo quiet allow_list close drop_links full_table full_keeps_used full_least_recent full_keeps_busy enforced_keeps_sessions arguments max_request)
        add_test(NAME reticulum_responder_${case} COMMAND test_responder ${case})
    endforeach()
    add_executable(test_transfer tests/test_transfer.c)
    target_link_libraries(test_transfer PRIVATE reticulum_c)
    foreach(case send large denied fetch refused unavailable no_compress arguments large_mtu stream_send stream_send_small stream_fetch stream_memory_client stream_failure stream_same_link stream_early_next stream_fetch_refused full_listener stream_arguments)
        add_test(NAME reticulum_transfer_${case} COMMAND test_transfer ${case})
    endforeach()
    foreach(case stream_send_big stream_fetch_big)
        add_test(NAME reticulum_transfer_${case} COMMAND test_transfer ${case})
        set_tests_properties(reticulum_transfer_${case} PROPERTIES TIMEOUT 300)
    endforeach()
    add_executable(test_requester tests/test_requester.c)
    target_link_libraries(test_requester PRIVATE reticulum_c)
    foreach(case deferred nested file echo phy no_route silent identify busy arguments progress_inline progress_resource progress_failed mtu_discovery mtu_discovery_off mtu_mixed mtu_default)
        add_test(NAME reticulum_requester_${case} COMMAND test_requester ${case})
    endforeach()
    add_executable(test_stamp tests/test_stamp.c)
    target_link_libraries(test_stamp PRIVATE reticulum_c)
    foreach(case workblock value generate find)
        add_test(NAME reticulum_stamp_${case} COMMAND test_stamp ${case})
    endforeach()
    add_executable(test_netstamp tests/test_netstamp.c)
    target_link_libraries(test_netstamp PRIVATE reticulum_c)
    foreach(case cost_encoding table value_and_valid find_low_cost find_key_low_cost identity_stamp find_exhausted ext_roundtrip ext_rejects announce_material)
        add_test(NAME reticulum_netstamp_${case} COMMAND test_netstamp ${case})
    endforeach()
    add_executable(test_node_stamps tests/test_node_stamps.c)
    target_link_libraries(test_node_stamps PRIVATE reticulum_c)
    foreach(case unenforced valid enforced per_interface relayed_unchanged pr_lengths pr_stamp pr_unenforced lr_unenforced lr_enforced emit_with_stamp emit_required emit_rejects emit_overlong pr_emission lr_emission lr_emission_unannounced pr_forwarded enforced_prefilter restored_route)
        add_test(NAME reticulum_node_stamps_${case} COMMAND test_node_stamps ${case})
    endforeach()
    add_executable(test_discovery tests/test_discovery.c)
    target_link_libraries(test_discovery PRIVATE reticulum_c)
    foreach(case packing parsing encryption helpers seal record_pack record_unpack record_status config_entries hostile_text autoconnect_version)
        add_test(NAME reticulum_discovery_${case} COMMAND test_discovery ${case})
    endforeach()
    add_executable(test_log tests/test_log.c)
    target_link_libraries(test_log PRIVATE reticulum_c)
    foreach(case filtering truncation names node link)
        add_test(NAME reticulum_log_${case} COMMAND test_log ${case})
    endforeach()
    add_executable(test_tunnel tests/test_tunnel.c)
    target_link_libraries(test_tunnel PRIVATE reticulum_c)
    foreach(case establish reject restore newer expire persist persist_hop_limit extension extension_reject peer peer_blackholed)
        add_test(NAME reticulum_tunnel_${case} COMMAND test_tunnel ${case})
    endforeach()
if(RNC_HAVE_OPENSSL)
    add_executable(test_security tests/test_security.c)
    target_link_libraries(test_security PRIVATE reticulum_c OpenSSL::Crypto)
    foreach(case ifac ratchet group ratchet_reference)
        add_test(NAME reticulum_security_${case} COMMAND test_security ${case})
    endforeach()
endif()
    add_executable(test_link_services tests/test_link_services.c)
    target_link_libraries(test_link_services PRIVATE reticulum_c)
    add_test(NAME reticulum_link_services COMMAND test_link_services)
    add_executable(test_stream tests/test_stream.c)
    target_link_libraries(test_stream PRIVATE reticulum_c)
    if(RNC_COMPRESSION)
        target_compile_definitions(test_stream PRIVATE RNC_HAVE_BZIP2=1)
        target_link_libraries(test_stream PRIVATE BZip2::BZip2)
    endif()
    add_test(NAME reticulum_stream COMMAND test_stream)
    add_executable(test_resource tests/test_resource.c)
    target_link_libraries(test_resource PRIVATE reticulum_c)
    foreach(case transfer segments invalid cancel quota window_fast window_slow window_very_slow window_shrinks timeout_rate stream stream_mixed stream_failure stream_arguments)
        add_test(NAME reticulum_resource_${case} COMMAND test_resource ${case})
    endforeach()
    if(RNC_COMPRESSION)
        add_test(NAME reticulum_resource_compression COMMAND test_resource compression)
    endif()
    add_test(NAME reticulum_resource_stream_big COMMAND test_resource stream_big)
    set_tests_properties(reticulum_resource_stream_big PROPERTIES TIMEOUT 300)
    # The fixture includes resource.c to inject allocation failures and inspect
    # private transfer state; all remaining modules come from the SDK.
    add_executable(test_resource_internal tests/test_resource_internal.c)
    target_link_libraries(test_resource_internal PRIVATE reticulum_c)
    if(RNC_COMPRESSION)
        target_compile_definitions(test_resource_internal PRIVATE RNC_HAVE_BZIP2=1)
        target_link_libraries(test_resource_internal PRIVATE BZip2::BZip2)
    endif()
    add_test(NAME reticulum_resource_timeouts COMMAND test_resource_internal)
    add_executable(test_resource_failures tests/test_resource_failures.c)
    target_link_libraries(test_resource_failures PRIVATE reticulum_c)
    if(RNC_COMPRESSION)
        target_compile_definitions(test_resource_failures PRIVATE RNC_HAVE_BZIP2=1)
        target_link_libraries(test_resource_failures PRIVATE BZip2::BZip2)
    endif()
    foreach(case allocation collision)
        add_test(NAME reticulum_resource_${case} COMMAND test_resource_failures ${case})
    endforeach()
    add_executable(test_service tests/test_service.c)
    target_link_libraries(test_service PRIVATE reticulum_c)
    foreach(case inline bulk denial bounds replay recovery backpressure bulk_replay file slow_response)
        add_test(NAME reticulum_service_${case} COMMAND test_service ${case})
    endforeach()
    add_executable(test_mtu tests/test_mtu.c)
    target_link_libraries(test_mtu PRIVATE reticulum_c)
    foreach(case negotiation full downgrade bounds framing stream)
        add_test(NAME reticulum_mtu_${case} COMMAND test_mtu ${case})
    endforeach()
    add_executable(test_service_expiry tests/test_service_expiry.c)
    target_link_libraries(test_service_expiry PRIVATE reticulum_c)
    add_test(NAME reticulum_service_expiry COMMAND test_service_expiry)
    add_executable(test_ipc tests/test_ipc.c)
    target_link_libraries(test_ipc PRIVATE reticulum_c)
    foreach(case handshake bounds query blackhole writer)
        add_test(NAME reticulum_ipc_${case} COMMAND test_ipc ${case})
    endforeach()
if(RNC_HAVE_OPENSSL)
    add_executable(test_rnc tests/test_rnc.c)
    target_link_libraries(test_rnc PRIVATE reticulum_c OpenSSL::Crypto)
    foreach(case identity packet framing announce hashes)
        add_test(NAME reticulum_${case} COMMAND test_rnc ${case})
    endforeach()
endif()
    add_executable(test_rnc_link tests/test_link.c)
    target_link_libraries(test_rnc_link PRIVATE reticulum_c)
    foreach(case handshake reliability lifecycle keepalive boundaries keepalive_scale stale reasons establishment getters phy)
        add_test(NAME reticulum_link_${case} COMMAND test_rnc_link ${case})
    endforeach()
    if(RNC_TOP_LEVEL)
        add_test(NAME installed_consumer COMMAND ${CMAKE_COMMAND}
            -DRNC_BUILD_ROOT=${CMAKE_BINARY_DIR} -DRNC_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
            -DRNC_CONFIG=$<CONFIG> -DRNC_TEST_CC=${CMAKE_C_COMPILER}
            -DRNC_CONSUMER_VERSION=${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/install_consumer.cmake)
    endif()
endif()
if(UNIX AND RNC_BUILD_EXAMPLES AND RNC_HAVE_OPENSSL)
    add_executable(reticulum-c-text examples/text_peer.c)
    target_link_libraries(reticulum-c-text PRIVATE reticulum_c OpenSSL::Crypto)
    target_compile_options(reticulum-c-text PRIVATE -Wall -Wextra -Wpedantic -Werror)
    install(TARGETS reticulum-c-text RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(BUILD_TESTING)
        add_executable(test_text_peer tests/test_text_peer.c)
        target_compile_options(test_text_peer PRIVATE -Wall -Wextra -Wpedantic -Werror)
        add_test(NAME text_peer COMMAND test_text_peer $<TARGET_FILE:reticulum-c-text> linked)
        set_tests_properties(text_peer PROPERTIES TIMEOUT 30 LABELS network)
    endif()
endif()
if(RNC_HAVE_OPENSSL)
    include(cmake/Interop.cmake)
endif()

if(RNC_HAVE_OPENSSL)
    include(cmake/Leviculum.cmake)
endif()

option(RNC_BUILD_HOST "Build the optional POSIX interface host and node daemon" ${RNC_HOST_DEFAULT})
if(UNIX AND RNC_BUILD_HOST AND RNC_HAVE_OPENSSL)
    add_library(reticulum_c_host src/host_posix.c)
    # An RNode reached over Bluetooth LE (port = ble://) goes through BlueZ on D-Bus. Built where libdbus is found
    # (Linux); without it such a port is refused. Not in the static release builds.
    option(RNC_BLE "Reach an RNode over Bluetooth LE through BlueZ (needs libdbus)" ON)
    set(RNC_HAVE_BLE OFF)
    if(RNC_BLE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(RNC_DBUS QUIET dbus-1)
            if(RNC_DBUS_FOUND)
                set(RNC_HAVE_BLE ON)
            endif()
        endif()
    endif()
    message(STATUS "Bluetooth LE RNodes (BlueZ): ${RNC_HAVE_BLE}")
    if(RNC_HAVE_BLE)
        target_sources(reticulum_c_host PRIVATE src/ble_bluez.c)
        target_compile_definitions(reticulum_c_host PRIVATE RNC_HAVE_BLE=1)
        target_include_directories(reticulum_c_host PRIVATE ${RNC_DBUS_INCLUDE_DIRS})
        # the libraries by name, not a pkg-config target: the installed CMake package must not need pkg-config
        target_link_libraries(reticulum_c_host PRIVATE ${RNC_DBUS_LINK_LIBRARIES})
    endif()
    add_library(reticulum_c::host ALIAS reticulum_c_host)
    set_target_properties(reticulum_c_host PROPERTIES EXPORT_NAME host VERSION ${PROJECT_VERSION} SOVERSION 4 C_EXTENSIONS OFF)
    find_package(Threads REQUIRED)
    target_link_libraries(reticulum_c_host PUBLIC reticulum_c Threads::Threads PRIVATE OpenSSL::Crypto)
    target_compile_features(reticulum_c_host PUBLIC c_std_11)
    target_compile_options(reticulum_c_host PRIVATE -Wall -Wextra -Wpedantic -Werror)
    install(TARGETS reticulum_c_host EXPORT reticulum_cTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-Wno-format-truncation RNC_HAVE_NO_FORMAT_TRUNCATION)
    if(RNC_HAVE_NO_FORMAT_TRUNCATION)
        set(RNC_NO_FORMAT_TRUNCATION -Wno-format-truncation)
    endif()
    if(RNC_BUILD_EXAMPLES)
        add_executable(reticulum-c-node examples/node_daemon.c)
        find_package(Threads REQUIRED)
        target_link_libraries(reticulum-c-node PRIVATE reticulum_c_host OpenSSL::Crypto Threads::Threads)
        target_compile_options(reticulum-c-node PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_compile_definitions(reticulum-c-node PRIVATE RNC_NODE_VERSION="${PROJECT_VERSION}")
        install(TARGETS reticulum-c-node RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-ctl examples/reticulum_ctl.c)
        target_link_libraries(reticulum-c-ctl PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-ctl PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-ctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-cp examples/reticulum_cp.c)
        target_link_libraries(reticulum-c-cp PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-cp PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-cp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-x examples/reticulum_x.c)
        target_link_libraries(reticulum-c-x PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-x PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-x RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-flash examples/reticulum_flash.c)
        target_link_libraries(reticulum-c-flash PRIVATE reticulum_c OpenSSL::Crypto)
        target_compile_options(reticulum-c-flash PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-flash RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-example-announce examples/example_announce.c)
        target_link_libraries(reticulum-c-example-announce PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-example-announce PRIVATE -Wall -Wextra -Wpedantic -Werror)
        add_executable(reticulum-c-example-request examples/example_request.c)
        target_link_libraries(reticulum-c-example-request PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-example-request PRIVATE -Wall -Wextra -Wpedantic -Werror)
        add_executable(reticulum-c-example-echo examples/example_echo.c)
        target_link_libraries(reticulum-c-example-echo PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-example-echo PRIVATE -Wall -Wextra -Wpedantic -Werror)
        foreach(example broadcast group ratchets)
            add_executable(reticulum-c-example-${example} examples/example_${example}.c)
            target_link_libraries(reticulum-c-example-${example} PRIVATE reticulum_c_host OpenSSL::Crypto)
            target_compile_options(reticulum-c-example-${example} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        endforeach()
        add_executable(reticulum-c-example-link examples/example_link.c)
        add_executable(reticulum-c-example-identify examples/example_identify.c)
        add_executable(reticulum-c-example-channel examples/example_channel.c)
        add_executable(reticulum-c-example-buffer examples/example_buffer.c)
        foreach(example link identify channel buffer)
            target_link_libraries(reticulum-c-example-${example} PRIVATE reticulum_c_host OpenSSL::Crypto)
            target_compile_options(reticulum-c-example-${example} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        endforeach()
        add_executable(reticulum-c-git examples/reticulum_git.c)
        target_link_libraries(reticulum-c-git PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-git PRIVATE -Wall -Wextra -Wpedantic -Werror ${RNC_NO_FORMAT_TRUNCATION})
        install(TARGETS reticulum-c-git RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-git-remote examples/reticulum_git_remote.c)
        target_link_libraries(reticulum-c-git-remote PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-git-remote PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-git-remote RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        if(BUILD_TESTING)
            add_executable(test_flash tests/test_flash.c)
            target_link_libraries(test_flash PRIVATE OpenSSL::Crypto)
            add_test(NAME reticulum_flash_emulated COMMAND test_flash $<TARGET_FILE:reticulum-c-flash>)
            add_executable(test_flash_stamp tests/test_flash_stamp.c)
            target_link_libraries(test_flash_stamp PRIVATE reticulum_c)
            add_test(NAME reticulum_flash_stamp COMMAND test_flash_stamp $<TARGET_FILE:reticulum-c-flash>)
            set_tests_properties(reticulum_flash_stamp PROPERTIES TIMEOUT 120)
            set_tests_properties(reticulum_flash_emulated PROPERTIES LABELS pty TIMEOUT 120)
            add_executable(test_nrf_dfu tests/test_nrf_dfu.c)
            add_test(NAME reticulum_nrf_dfu_emulated COMMAND test_nrf_dfu $<TARGET_FILE:reticulum-c-flash>)
            set_tests_properties(reticulum_nrf_dfu_emulated PROPERTIES LABELS pty TIMEOUT 180)
            add_executable(test_rngit_san tests/test_rngit_san.c)
            target_link_libraries(test_rngit_san PRIVATE reticulum_c_host OpenSSL::Crypto)
            add_test(NAME reticulum_rngit_san COMMAND test_rngit_san)
            add_executable(test_rngit_server tests/test_rngit_server.c)
            target_link_libraries(test_rngit_server PRIVATE reticulum_c_host OpenSSL::Crypto)
            target_compile_options(test_rngit_server PRIVATE -Wall -Wextra -Wno-unused-function ${RNC_NO_FORMAT_TRUNCATION})
            add_test(NAME reticulum_rngit_server COMMAND test_rngit_server)
            add_executable(test_rngit_pages tests/test_rngit_pages.c)
            target_link_libraries(test_rngit_pages PRIVATE reticulum_c_host OpenSSL::Crypto)
            target_compile_options(test_rngit_pages PRIVATE -Wall -Wextra -Wno-unused-function -Wno-format-truncation)
            add_test(NAME reticulum_rngit_pages COMMAND test_rngit_pages)
            set_tests_properties(reticulum_rngit_pages PROPERTIES TIMEOUT 300)
            find_program(RNC_BASH bash)
            find_program(RNC_GIT git)
            if(RNC_BASH AND RNC_GIT)
                add_test(NAME reticulum_git_roundtrip COMMAND ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_roundtrip.sh c_client
                    $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>)
                set_tests_properties(reticulum_git_roundtrip PROPERTIES LABELS network TIMEOUT 240)
                add_test(NAME reticulum_git_roundtrip_enforcing COMMAND ${CMAKE_COMMAND} -E env
                    RNC_GIT_ENFORCE=1 RNC_STAMP_VALUE=10 ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_roundtrip.sh c_client
                    $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>)
                set_tests_properties(reticulum_git_roundtrip_enforcing PROPERTIES LABELS network TIMEOUT 240)
                add_test(NAME reticulum_git_manage COMMAND ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_manage.sh c_client
                    $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>)
                set_tests_properties(reticulum_git_manage PROPERTIES LABELS network TIMEOUT 300)
                if(RNC_INTEROP_TESTS)
                    foreach(mode ref_client ref_server)
                        add_test(NAME reticulum_git_${mode} COMMAND ${CMAKE_COMMAND} -E env
                            "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                            ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_roundtrip.sh ${mode}
                            $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>
                            ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
                        set_tests_properties(reticulum_git_${mode} PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 300)
                        add_test(NAME reticulum_git_manage_${mode} COMMAND ${CMAKE_COMMAND} -E env
                            "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                            ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_manage.sh ${mode}
                            $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>
                            ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
                        set_tests_properties(reticulum_git_manage_${mode} PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 400)
                    endforeach()
                    add_test(NAME reticulum_git_roundtrip_enforcing_rns COMMAND ${CMAKE_COMMAND} -E env
                        "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}" RNC_GIT_ENFORCE=ref RNC_STAMP_VALUE=10
                        ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_roundtrip.sh c_client
                        $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git> $<TARGET_FILE:reticulum-c-git-remote>
                        ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
                    set_tests_properties(reticulum_git_roundtrip_enforcing_rns PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 300)
                    add_test(NAME reticulum_git_pages_diff COMMAND ${CMAKE_COMMAND} -E env
                        "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                        ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/git_pages.sh
                        $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-git>
                        ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
                    set_tests_properties(reticulum_git_pages_diff PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 900)
                endif()
            endif()
        endif()
        add_executable(reticulum-c-git-cs examples/reticulum_gitcs.c)
        target_link_libraries(reticulum-c-git-cs PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-git-cs PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-git-cs RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        if(BUILD_TESTING)
            find_program(RNC_BASH bash)
            find_program(RNC_GIT git)
            if(RNC_BASH AND RNC_GIT)
                add_test(NAME reticulum_git_cs COMMAND ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/test_git_cs.sh $<TARGET_FILE:reticulum-c-git-cs>)
                set_tests_properties(reticulum_git_cs PROPERTIES TIMEOUT 120)
                if(RNC_INTEROP_TESTS)
                    add_test(NAME reticulum_git_cs_interop COMMAND ${CMAKE_COMMAND} -E env
                        "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                        ${RNC_BASH} ${CMAKE_SOURCE_DIR}/tests/test_git_cs.sh $<TARGET_FILE:reticulum-c-git-cs>
                        ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
                    set_tests_properties(reticulum_git_cs_interop PROPERTIES LABELS reticulum_interop TIMEOUT 180)
                endif()
            endif()
        endif()
        add_executable(reticulum-c-git-admin examples/reticulum_git_admin.c)
        target_link_libraries(reticulum-c-git-admin PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-git-admin PRIVATE -Wall -Wextra -Wpedantic -Werror ${RNC_NO_FORMAT_TRUNCATION})
        install(TARGETS reticulum-c-git-admin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        if(BUILD_TESTING)
            add_executable(test_rngit_admin tests/test_rngit_admin.c)
            target_link_libraries(test_rngit_admin PRIVATE reticulum_c_host OpenSSL::Crypto)
            target_compile_options(test_rngit_admin PRIVATE -Wall -Wextra -Wno-unused-function ${RNC_NO_FORMAT_TRUNCATION})
            add_test(NAME reticulum_rngit_admin COMMAND test_rngit_admin)
        endif()
        add_executable(reticulum-c-sh examples/reticulum_sh.c)
        target_link_libraries(reticulum-c-sh PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(reticulum-c-sh PRIVATE -Wall -Wextra -Wpedantic -Werror)
        install(TARGETS reticulum-c-sh RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        add_executable(reticulum-c-rnodeconf examples/reticulum_rnodeconf.c)
        target_link_libraries(reticulum-c-rnodeconf PRIVATE OpenSSL::Crypto m)
        target_compile_options(reticulum-c-rnodeconf PRIVATE -Wall -Wextra -Wpedantic -Werror ${RNC_NO_FORMAT_TRUNCATION})
        install(TARGETS reticulum-c-rnodeconf RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        if(BUILD_TESTING)
            add_executable(test_rnodeconf tests/test_rnodeconf.c)
            target_link_libraries(test_rnodeconf PRIVATE OpenSSL::Crypto)
            foreach(case info bad settings refusals signature)
                add_test(NAME reticulum_rnodeconf_${case} COMMAND ${CMAKE_COMMAND} -E env TZ=UTC
                    $<TARGET_FILE:test_rnodeconf> $<TARGET_FILE:reticulum-c-rnodeconf> ${case})
                set_tests_properties(reticulum_rnodeconf_${case} PROPERTIES LABELS pty TIMEOUT 60)
            endforeach()
        endif()
    endif()
    if(BUILD_TESTING)
        add_executable(test_host tests/test_host.c)
        target_link_libraries(test_host PRIVATE reticulum_c_host OpenSSL::Crypto)
        foreach(case codecs serial network keys rnode rnode_extras rnode_detect rnode_signal rnode_stats rnode_tcp pipe ax25 fast_flap listen_limits tcp_options i2p_tunneled connect_late_clock no_output identity_files await_path serial_params kiss log tunnel pressure ingress_control egress_control idle_connections local_place stuck_local stuck_outgoing slow_reader slow_outgoing slow_air slow_device slow_callsign slow_pace slow_announces slow_share slow_old slow_transfer refuse_local full_tables udp unix device policy)
            add_test(NAME reticulum_host_${case} COMMAND test_host ${case})
        endforeach()
        set_tests_properties(reticulum_host_serial reticulum_host_kiss reticulum_host_rnode reticulum_host_rnode_extras reticulum_host_rnode_detect reticulum_host_rnode_signal reticulum_host_rnode_stats reticulum_host_pipe reticulum_host_ax25 reticulum_host_pressure reticulum_host_slow_device reticulum_host_slow_callsign
            PROPERTIES LABELS pty)
        set_tests_properties(reticulum_host_network reticulum_host_udp reticulum_host_await_path reticulum_host_rnode_tcp
            PROPERTIES LABELS network TIMEOUT 30)
        add_executable(test_rnode_multi tests/test_rnode_multi.c)
        target_link_libraries(test_rnode_multi PRIVATE reticulum_c_host OpenSSL::Crypto)
        foreach(case configure transmit receive refusals stats station_id ready_timeout)
            add_test(NAME reticulum_rnode_multi_${case} COMMAND test_rnode_multi ${case})
            set_tests_properties(reticulum_rnode_multi_${case} PROPERTIES LABELS pty TIMEOUT 60)
        endforeach()
        if(RNC_BUILD_EXAMPLES)
            add_test(NAME reticulum_rnode_multi_daemon COMMAND test_rnode_multi daemon $<TARGET_FILE:reticulum-c-node>)
            set_tests_properties(reticulum_rnode_multi_daemon PROPERTIES LABELS pty TIMEOUT 60)
        endif()
        add_executable(test_weave tests/test_weave.c)
        target_link_libraries(test_weave PRIVATE reticulum_c_host OpenSSL::Crypto)
        foreach(case handshake silent endpoints receive transmit refusals status)
            add_test(NAME reticulum_weave_${case} COMMAND test_weave ${case})
            set_tests_properties(reticulum_weave_${case} PROPERTIES LABELS pty TIMEOUT 60)
        endforeach()
        if(RNC_BUILD_EXAMPLES)
            add_test(NAME reticulum_weave_daemon_status COMMAND test_weave daemon_status
                $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_weave_daemon_status PROPERTIES LABELS "network;pty" TIMEOUT 120)
            add_test(NAME reticulum_weave_daemon COMMAND test_weave daemon $<TARGET_FILE:reticulum-c-node>)
            set_tests_properties(reticulum_weave_daemon PROPERTIES LABELS pty TIMEOUT 60)
        endif()
        add_executable(fake_sam tests/fake_sam.c)
        target_link_libraries(fake_sam PRIVATE reticulum_c OpenSSL::Crypto)
        if(RNC_HAVE_BLE)
            add_executable(test_ble tests/test_ble.c)
            target_include_directories(test_ble PRIVATE ${RNC_DBUS_INCLUDE_DIRS})
            target_link_libraries(test_ble PRIVATE reticulum_c_host ${RNC_DBUS_LINK_LIBRARIES})
            foreach(case any address name reconnect refused)
                add_test(NAME reticulum_ble_${case} COMMAND test_ble ${case})
                set_tests_properties(reticulum_ble_${case} PROPERTIES LABELS network TIMEOUT 90)
            endforeach()
        endif()
        add_executable(test_i2p_host tests/test_i2p_host.c)
        target_link_libraries(test_i2p_host PRIVATE reticulum_c_host OpenSSL::Crypto)
        foreach(case session peers peer_forms retry router_restart bad_key keepalive tunnel_state sam_env stuck)
            add_test(NAME reticulum_i2p_host_${case} COMMAND test_i2p_host $<TARGET_FILE:fake_sam> ${case})
            set_tests_properties(reticulum_i2p_host_${case} PROPERTIES LABELS network TIMEOUT 60)
        endforeach()
        add_executable(test_host_internal tests/test_host_internal.c)
        target_link_libraries(test_host_internal PRIVATE reticulum_c OpenSSL::Crypto)
        add_test(NAME reticulum_host_internal COMMAND test_host_internal)
        add_executable(test_host_stamp tests/test_host_stamp.c)
        target_link_libraries(test_host_stamp PRIVATE reticulum_c_host)
        add_test(NAME reticulum_host_stamp COMMAND test_host_stamp)
        add_executable(test_node_rpc tests/test_node_rpc.c)
        target_link_libraries(test_node_rpc PRIVATE reticulum_c_host OpenSSL::Crypto)
        add_test(NAME reticulum_node_rpc COMMAND test_node_rpc)
        if(RNC_BUILD_EXAMPLES)
            add_executable(test_sh_line tests/test_sh_line.c)
            add_test(NAME reticulum_sh_line COMMAND test_sh_line)
            add_executable(test_node_process tests/test_node_process.c)
            target_link_libraries(test_node_process PRIVATE reticulum_c_host OpenSSL::Crypto)
            foreach(case cli panic backbone_device mtu network shared blackhole management sources probe netid disc_announce disc_listen disc_full disc_local disc_local_name disc_reload disc_autoconnect logging tunnel_persist stamper stamper_shutdown stamper_requests)
                add_test(NAME reticulum_node_process_${case} COMMAND test_node_process
                    $<TARGET_FILE:reticulum-c-node> ${case})
            endforeach()
            set_tests_properties(reticulum_node_process_disc_local_name PROPERTIES SKIP_RETURN_CODE 77)
            add_test(NAME reticulum_node_process_i2p COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> i2p $<TARGET_FILE:fake_sam>)
            set_tests_properties(reticulum_node_process_i2p PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_sh_tools COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> sh_tools $<TARGET_FILE:reticulum-c-sh>)
            set_tests_properties(reticulum_node_process_sh_tools PROPERTIES LABELS network TIMEOUT 120)
            foreach(case read stuck closed)
                add_test(NAME reticulum_node_process_sh_input_${case} COMMAND test_node_process
                    $<TARGET_FILE:reticulum-c-node> sh_input $<TARGET_FILE:reticulum-c-sh> ${case})
                set_tests_properties(reticulum_node_process_sh_input_${case} PROPERTIES LABELS network TIMEOUT 180)
            endforeach()
            add_test(NAME reticulum_node_process_x_tools COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> x_tools $<TARGET_FILE:reticulum-c-x>)
            set_tests_properties(reticulum_node_process_x_tools PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_x_limits COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> x_limits $<TARGET_FILE:reticulum-c-x>)
            set_tests_properties(reticulum_node_process_x_limits PROPERTIES LABELS network TIMEOUT 200)
            add_test(NAME reticulum_node_process_ctl_remote COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> ctl_remote $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_ctl_remote PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_examples COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> examples $<TARGET_FILE:reticulum-c-example-announce> $<TARGET_FILE:reticulum-c-example-request> $<TARGET_FILE:reticulum-c-example-echo>)
            set_tests_properties(reticulum_node_process_examples PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_chat_examples COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> chat_examples $<TARGET_FILE:reticulum-c-example-broadcast>
                $<TARGET_FILE:reticulum-c-example-group> $<TARGET_FILE:reticulum-c-example-ratchets>)
            set_tests_properties(reticulum_node_process_chat_examples PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_link_examples COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> link_examples $<TARGET_FILE:reticulum-c-example-link>
                $<TARGET_FILE:reticulum-c-example-identify>)
            set_tests_properties(reticulum_node_process_link_examples PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_stream_examples COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> stream_examples $<TARGET_FILE:reticulum-c-example-channel>
                $<TARGET_FILE:reticulum-c-example-buffer>)
            set_tests_properties(reticulum_node_process_stream_examples PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_cp_tools COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> cp_tools $<TARGET_FILE:reticulum-c-cp>)
            set_tests_properties(reticulum_node_process_cp_tools PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_shared_unix COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> shared_unix $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_shared_unix PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_disc_list COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> disc_list $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_disc_list PROPERTIES LABELS network TIMEOUT 60)
            # it measures peak memory, which the sanitizers inflate many times over, so it runs in normal builds only
            if(NOT RNC_SANITIZERS AND NOT APPLE) # peak memory is counted differently on macOS, whose runners are slow too
                add_test(NAME reticulum_node_process_cp_big COMMAND test_node_process
                    $<TARGET_FILE:reticulum-c-node> cp_big $<TARGET_FILE:reticulum-c-cp>)
                set_tests_properties(reticulum_node_process_cp_big PROPERTIES LABELS network TIMEOUT 600)
            endif()
            add_test(NAME reticulum_node_process_tunnel_peers COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> tunnel_peers $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_tunnel_peers PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_status_options COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> status_options $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_status_options PROPERTIES LABELS network TIMEOUT 90)
            add_test(NAME reticulum_node_process_traffic_stats COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> traffic_stats $<TARGET_FILE:reticulum-c-ctl> $<TARGET_FILE:reticulum-c-cp>)
            set_tests_properties(reticulum_node_process_traffic_stats PROPERTIES LABELS network TIMEOUT 90)
            add_test(NAME reticulum_node_process_tool_stamps COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> tool_stamps $<TARGET_FILE:reticulum-c-cp>
                $<TARGET_FILE:reticulum-c-x> $<TARGET_FILE:reticulum-c-sh> $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_tool_stamps PROPERTIES LABELS network TIMEOUT 120)
            add_test(NAME reticulum_node_process_rnid_request COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> rnid_request $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_rnid_request PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_enforce_default COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> enforce_default)
            set_tests_properties(reticulum_node_process_enforce_default PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_enforce_announce_tool COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> enforce_announce_tool $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_enforce_announce_tool PROPERTIES LABELS network TIMEOUT 60)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux") # connects from several 127.x addresses
                add_test(NAME reticulum_node_process_filters COMMAND test_node_process
                    $<TARGET_FILE:reticulum-c-node> filters)
                set_tests_properties(reticulum_node_process_filters PROPERTIES LABELS network TIMEOUT 60)
            endif()
            add_test(NAME reticulum_node_process_i2p_status COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> i2p_status $<TARGET_FILE:fake_sam> $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_i2p_status PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_radio_status COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> radio_status $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_radio_status PROPERTIES LABELS network TIMEOUT 60)
            add_test(NAME reticulum_node_process_cli_tools COMMAND test_node_process
                $<TARGET_FILE:reticulum-c-node> cli_tools $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_node_process_cli_tools PROPERTIES LABELS network TIMEOUT 60)
            set_tests_properties(reticulum_node_process_cli PROPERTIES TIMEOUT 20)
            # AutoInterface over virtual cables between private network namespaces; skipped where they are not allowed
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                set(RNC_IN_NAMESPACE "unshare -rn true 2>/dev/null || exit 77; exec unshare -rn sh \"$0\" \"$@\"")
                add_test(NAME reticulum_node_auto_devices COMMAND sh -c "${RNC_IN_NAMESPACE}"
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/auto_netns.sh $<TARGET_FILE:reticulum-c-node>
                    $<TARGET_FILE:reticulum-c-ctl>)
                set_tests_properties(reticulum_node_auto_devices PROPERTIES
                    LABELS network TIMEOUT 240 SKIP_RETURN_CODE 77)
                # host names for TCP clients, with a private hosts file and name server
                add_test(NAME reticulum_node_tcp_names COMMAND sh -c
                    "unshare -rmn true 2>/dev/null || exit 77; exec unshare -rmn sh \"$0\" \"$@\""
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp_names.sh $<TARGET_FILE:reticulum-c-node>)
                set_tests_properties(reticulum_node_tcp_names PROPERTIES
                    LABELS network TIMEOUT 200 SKIP_RETURN_CODE 77)
            endif()
            set_tests_properties(reticulum_node_process_network reticulum_node_process_backbone_device reticulum_node_process_shared
                reticulum_node_process_management
                reticulum_node_process_sources reticulum_node_process_probe reticulum_node_process_netid reticulum_node_process_disc_announce reticulum_node_process_disc_listen reticulum_node_process_disc_full reticulum_node_process_disc_local reticulum_node_process_disc_local_name reticulum_node_process_disc_reload reticulum_node_process_disc_autoconnect reticulum_node_process_logging reticulum_node_process_tunnel_persist reticulum_node_process_stamper reticulum_node_process_stamper_shutdown reticulum_node_process_stamper_requests
                PROPERTIES LABELS network TIMEOUT 60)
            if(RNC_INTEROP_TESTS)
                add_test(NAME reticulum_node_process_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> rns
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 60)
                add_test(NAME reticulum_node_process_shared_unix_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> shared_unix_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_shared_unix_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 60)
                add_test(NAME reticulum_node_process_stamps_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> stamps_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_stamps_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 240)
                add_test(NAME reticulum_node_process_tunnel_peers_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> tunnel_peers_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_tunnel_peers_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_status_options_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> status_options_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_status_options_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_traffic_stats_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> traffic_stats_ref
                    $<TARGET_FILE:reticulum-c-ctl> $<TARGET_FILE:reticulum-c-cp> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_traffic_stats_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 150)
                add_test(NAME reticulum_node_process_tool_stamps_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> tool_stamps_ref
                    $<TARGET_FILE:reticulum-c-cp> $<TARGET_FILE:reticulum-c-x> $<TARGET_FILE:reticulum-c-sh>
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_tool_stamps_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_stamps_enforcing_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> stamps_enforcing_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_stamps_enforcing_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 240)
                add_test(NAME reticulum_node_process_defaults_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> defaults_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_defaults_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 300)
                add_test(NAME reticulum_node_process_links_enforcing_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> links_enforcing_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_links_enforcing_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_live_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> live_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_live_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 600)
                add_test(NAME reticulum_node_process_disc_list_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> disc_list_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_disc_list_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_echo_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> echo_ref
                    $<TARGET_FILE:reticulum-c-example-echo> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_echo_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_chat_examples_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> chat_examples_ref
                    $<TARGET_FILE:reticulum-c-example-broadcast> $<TARGET_FILE:reticulum-c-example-group>
                    $<TARGET_FILE:reticulum-c-example-ratchets> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_chat_examples_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_link_examples_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> link_examples_ref
                    $<TARGET_FILE:reticulum-c-example-link> $<TARGET_FILE:reticulum-c-example-identify>
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_link_examples_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 240)
                add_test(NAME reticulum_node_process_stream_examples_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> stream_examples_ref
                    $<TARGET_FILE:reticulum-c-example-channel> $<TARGET_FILE:reticulum-c-example-buffer>
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_stream_examples_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 240)
                add_test(NAME reticulum_node_process_rnid_announce_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> rnid_announce_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_rnid_announce_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_rnid_request_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> rnid_request_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_rnid_request_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_ctl_rnsd_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> ctl_rnsd_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_ctl_rnsd_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 150)
                if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                    add_test(NAME reticulum_node_auto_devices_rns COMMAND ${CMAKE_COMMAND} -E env
                        "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                        sh -c "${RNC_IN_NAMESPACE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/auto_netns.sh
                        $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-ctl>
                        ${Python3_EXECUTABLE} "${RNC_REFERENCE_DIR}")
                    set_tests_properties(reticulum_node_auto_devices_rns PROPERTIES
                        LABELS "reticulum_interop;network" TIMEOUT 240 SKIP_RETURN_CODE 77)
                endif()
                add_test(NAME reticulum_node_process_i2p_status_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> i2p_status_ref
                    $<TARGET_FILE:fake_sam> $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_i2p_status_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_radio_status_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> radio_status_ref
                    $<TARGET_FILE:reticulum-c-ctl> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_radio_status_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 90)
                add_test(NAME reticulum_node_process_cp_big_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> cp_big_ref
                    $<TARGET_FILE:reticulum-c-cp> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_cp_big_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 900)
                add_test(NAME reticulum_rnodeconf_rns COMMAND ${CMAKE_COMMAND} -E env TZ=UTC
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_rnodeconf> $<TARGET_FILE:reticulum-c-rnodeconf> ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_rnodeconf_rns PROPERTIES LABELS "reticulum_interop;pty" TIMEOUT 300)
                add_test(NAME reticulum_node_process_cp_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> cp_ref
                    $<TARGET_FILE:reticulum-c-cp> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_cp_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_x_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> x_ref
                    $<TARGET_FILE:reticulum-c-x> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_x_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_sh_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> sh_ref
                    $<TARGET_FILE:reticulum-c-sh> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_sh_rns
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_executable(test_ratchet_reference tests/test_ratchet_reference.c)
                target_link_libraries(test_ratchet_reference PRIVATE reticulum_c OpenSSL::Crypto)
                add_executable(test_netstamp_reference tests/test_netstamp_reference.c)
                target_link_libraries(test_netstamp_reference PRIVATE reticulum_c)
                add_test(NAME reticulum_netstamp_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_netstamp_reference> ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/netstamp_reference.py)
                set_tests_properties(reticulum_netstamp_rns PROPERTIES LABELS "reticulum_interop" TIMEOUT 120)
                add_test(NAME reticulum_ratchet_file_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_ratchet_reference> ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_ratchet_file_rns PROPERTIES LABELS "reticulum_interop" TIMEOUT 60)
                add_test(NAME reticulum_cli_id_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-ctl> cli_id_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_cli_id_rns
                    PROPERTIES LABELS "reticulum_interop" TIMEOUT 60)
                add_test(NAME reticulum_node_process_backbone COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> backbone
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                add_test(NAME reticulum_node_process_remote COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> remote
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                add_test(NAME reticulum_node_process_source_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> source_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_source_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_probe_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> probe_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_probe_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_netid_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> netid_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_netid_ref
                    PROPERTIES LABELS "reticulum_interop" TIMEOUT 60)
                add_test(NAME reticulum_node_process_disc_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> disc_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_disc_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_node_process_disc_listen_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> disc_listen_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_disc_listen_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 180)
                add_test(NAME reticulum_node_process_tunnel_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> tunnel_ref
                    "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_tunnel_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                add_test(NAME reticulum_rnode_multi_reference COMMAND
                    $<TARGET_FILE:test_rnode_multi> reference ${Python3_EXECUTABLE} "${RNC_REFERENCE_DIR}")
                set_tests_properties(reticulum_rnode_multi_reference
                    PROPERTIES LABELS "reticulum_interop;pty" TIMEOUT 120)
                add_test(NAME reticulum_weave_daemon_status_rns COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_weave> daemon_status $<TARGET_FILE:reticulum-c-node>
                    $<TARGET_FILE:reticulum-c-ctl> ${Python3_EXECUTABLE} "${RNC_REFERENCE_DIR}")
                set_tests_properties(reticulum_weave_daemon_status_rns
                    PROPERTIES LABELS "reticulum_interop;network;pty" TIMEOUT 120)
                add_test(NAME reticulum_weave_reference COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_weave> reference ${Python3_EXECUTABLE} "${RNC_REFERENCE_DIR}")
                set_tests_properties(reticulum_weave_reference
                    PROPERTIES LABELS "reticulum_interop;pty" TIMEOUT 120)
                add_test(NAME reticulum_node_process_i2p_ref COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                    $<TARGET_FILE:test_node_process> $<TARGET_FILE:reticulum-c-node> i2p_ref
                    $<TARGET_FILE:fake_sam> "${RNC_REFERENCE_DIR}" ${Python3_EXECUTABLE})
                set_tests_properties(reticulum_node_process_i2p_ref
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 400)
                set_tests_properties(reticulum_node_process_remote
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
                set_tests_properties(reticulum_node_process_backbone
                    PROPERTIES LABELS "reticulum_interop;network" TIMEOUT 120)
            endif()
        endif()
    endif()
endif()

# SX1302 concentrator as an RNode (mcu/sx1302): Linux only, opt-in, needs a built
# Lora-net/sx1302_hal checkout (run `make` in it first). See mcu/sx1302/README.md.
set(RNC_SX1302_HAL "" CACHE PATH "Built sx1302_hal checkout for reticulum-c-rnode-sx1302")
if(RNC_SX1302_HAL)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "RNC_SX1302_HAL: the SX1302 RNode needs Linux (spidev, GPIO character device)")
    endif()
    foreach(rnc_lgw_file libloragw/libloragw.a libtools/libtinymt32.a libloragw/inc/config.h)
        if(NOT EXISTS "${RNC_SX1302_HAL}/${rnc_lgw_file}")
            message(FATAL_ERROR "RNC_SX1302_HAL: ${RNC_SX1302_HAL}/${rnc_lgw_file} missing; run make in sx1302_hal")
        endif()
    endforeach()
    file(GLOB RNC_SX1302_RADIO_SRCS ${CMAKE_SOURCE_DIR}/mcu/radio/*.c)
    add_executable(reticulum-c-rnode-sx1302 mcu/concentrator/rnode_concentrator.c mcu/sx1302/conc_sx1302.c
        mcu/sx1302/rnc_sx1302.c
        ${RNC_SX1302_RADIO_SRCS})
    target_include_directories(reticulum-c-rnode-sx1302 PRIVATE mcu/radio mcu/concentrator mcu/sx1302
        ${RNC_SX1302_HAL}/libloragw/inc)
    target_link_libraries(reticulum-c-rnode-sx1302 PRIVATE
        ${RNC_SX1302_HAL}/libloragw/libloragw.a ${RNC_SX1302_HAL}/libtools/libtinymt32.a rt m)
    target_compile_options(reticulum-c-rnode-sx1302 PRIVATE -Wall -Wextra)
    install(TARGETS reticulum-c-rnode-sx1302 RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(BUILD_TESTING)
        # The program against the real libloragw: every configuration call must be accepted, so that it gets as far
        # as opening the SPI device, which is made not to exist (-15). No hardware is touched.
        foreach(rnc_case "915000000;125000;8;17;-15" "915000000;500000;7;27;-15" "868000000;250000;12;10;-15"
                "1010000000;125000;8;17;-6")
            list(GET rnc_case 0 f)
            list(GET rnc_case 1 bw)
            list(GET rnc_case 2 sf)
            list(GET rnc_case 3 txp)
            list(GET rnc_case 4 expect)
            add_test(NAME reticulum_sx1302_library_${f}_${bw}_${sf}_${txp} COMMAND reticulum-c-rnode-sx1302
                --no-reset --spi /nonexistent/spidev --freq ${f} --bw ${bw} --sf ${sf} --cr 5 --txp ${txp})
            set_tests_properties(reticulum_sx1302_library_${f}_${bw}_${sf}_${txp} PROPERTIES
                PASS_REGULAR_EXPRESSION "concentrator did not start \\(${expect}\\)" LABELS "mcu;sx1302" TIMEOUT 30)
        endforeach()
        # the modem against a libloragw test double: no concentrator needed
        add_executable(test_sx1302 mcu/sx1302/tests/test_sx1302.c mcu/sx1302/tests/fake_lgw.c
            mcu/sx1302/rnc_sx1302.c ${RNC_SX1302_RADIO_SRCS})
        target_include_directories(test_sx1302 PRIVATE mcu/radio mcu/sx1302 ${RNC_SX1302_HAL}/libloragw/inc)
        target_link_libraries(test_sx1302 PRIVATE m)
        add_test(NAME reticulum_sx1302_modem COMMAND test_sx1302)
        set_tests_properties(reticulum_sx1302_modem PROPERTIES LABELS "mcu;sx1302" TIMEOUT 60)
    endif()
endif()

# SX1301/SX1257 concentrator as an RNode (mcu/sx1301): Linux only, opt-in, needs a Lora-net/lora_gateway checkout
# whose libloragw is built. See mcu/sx1301/README.md. Its symbols clash with sx1302_hal's: one program per chip.
set(RNC_SX1301_HAL "" CACHE PATH "Built lora_gateway checkout for reticulum-c-rnode-sx1301")
if(RNC_SX1301_HAL)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "RNC_SX1301_HAL: the SX1301 RNode needs Linux (spidev, GPIO character device)")
    endif()
    foreach(rnc_lgw_file libloragw/libloragw.a libloragw/inc/config.h)
        if(NOT EXISTS "${RNC_SX1301_HAL}/${rnc_lgw_file}")
            message(FATAL_ERROR "RNC_SX1301_HAL: ${RNC_SX1301_HAL}/${rnc_lgw_file} missing; run make -C libloragw")
        endif()
    endforeach()
    file(GLOB RNC_SX1301_RADIO_SRCS ${CMAKE_SOURCE_DIR}/mcu/radio/*.c)
    set(RNC_SX1301_PROGRAM_SRCS mcu/concentrator/rnode_concentrator.c mcu/sx1301/conc_sx1301.c
        mcu/sx1301/rnc_sx1301.c ${RNC_SX1301_RADIO_SRCS})
    add_executable(reticulum-c-rnode-sx1301 ${RNC_SX1301_PROGRAM_SRCS})
    target_include_directories(reticulum-c-rnode-sx1301 PRIVATE mcu/radio mcu/concentrator mcu/sx1301
        ${RNC_SX1301_HAL}/libloragw/inc)
    target_link_libraries(reticulum-c-rnode-sx1301 PRIVATE ${RNC_SX1301_HAL}/libloragw/libloragw.a rt m)
    target_compile_options(reticulum-c-rnode-sx1301 PRIVATE -Wall -Wextra)
    install(TARGETS reticulum-c-rnode-sx1301 RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(BUILD_TESTING)
        # The program against the real libloragw: every configuration call must be accepted, so that it gets as far
        # as opening the SPI device (-15). Only on a machine without that device, as its path is fixed in the library.
        if(NOT EXISTS /dev/spidev0.0 AND NOT EXISTS /dev/spidev1.0)
            foreach(rnc_case "915000000;500000;8;20;-15" "915000000;125000;12;0;-15" "868000000;250000;7;26;-15"
                    "433000000;125000;8;10;-6")
                list(GET rnc_case 0 f)
                list(GET rnc_case 1 bw)
                list(GET rnc_case 2 sf)
                list(GET rnc_case 3 txp)
                list(GET rnc_case 4 expect)
                add_test(NAME reticulum_sx1301_library_${f}_${bw}_${sf}_${txp} COMMAND reticulum-c-rnode-sx1301
                    --once --no-reset --freq ${f} --bw ${bw} --sf ${sf} --cr 5 --txp ${txp})
                set_tests_properties(reticulum_sx1301_library_${f}_${bw}_${sf}_${txp} PROPERTIES
                    PASS_REGULAR_EXPRESSION "concentrator did not start \\(${expect}\\)" LABELS "mcu;sx1301"
                    TIMEOUT 30)
            endforeach()
        endif()
        # the whole program with a stand-in card, and a real node on its pty
        add_executable(rnode_sx1301_fake ${RNC_SX1301_PROGRAM_SRCS} mcu/sx1301/tests/fake_lgw.c
            mcu/sx1301/tests/fake_env.c)
        target_include_directories(rnode_sx1301_fake PRIVATE mcu/radio mcu/concentrator mcu/sx1301
            ${RNC_SX1301_HAL}/libloragw/inc)
        target_link_libraries(rnode_sx1301_fake PRIVATE m)
        target_compile_options(rnode_sx1301_fake PRIVATE -Wall -Wextra)
        find_program(RNC_BASH_SX1301 bash)
        if(RNC_BASH_SX1301 AND TARGET reticulum-c-node AND TARGET reticulum-c-ctl)
            add_test(NAME reticulum_sx1301_program COMMAND ${RNC_BASH_SX1301}
                ${CMAKE_SOURCE_DIR}/mcu/sx1301/tests/test_rnode_sx1301.sh $<TARGET_FILE:rnode_sx1301_fake>
                $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:reticulum-c-ctl>)
            set_tests_properties(reticulum_sx1301_program PROPERTIES LABELS "mcu;sx1301" TIMEOUT 180)
        endif()
        # the modem against a libloragw test double: no concentrator needed
        add_executable(test_sx1301 mcu/sx1301/tests/test_sx1301.c mcu/sx1301/tests/fake_lgw.c
            mcu/sx1301/rnc_sx1301.c ${RNC_SX1301_RADIO_SRCS})
        target_include_directories(test_sx1301 PRIVATE mcu/radio mcu/sx1301 ${RNC_SX1301_HAL}/libloragw/inc)
        target_compile_options(test_sx1301 PRIVATE -Wall -Wextra)
        target_link_libraries(test_sx1301 PRIVATE m)
        add_test(NAME reticulum_sx1301_modem COMMAND test_sx1301)
        set_tests_properties(reticulum_sx1301_modem PROPERTIES LABELS "mcu;sx1301" TIMEOUT 60)
    endif()
endif()

# MCU example firmware (mcu/): the portable application and its host build need the
# mcu profile; the test that runs it against reticulum-c-node builds the firmware in
# its own build directory, so it is registered from the default build.
if(RNC_PROFILE STREQUAL "mcu")
    add_subdirectory(mcu)
endif()
if(BUILD_TESTING AND RNC_TOP_LEVEL AND UNIX AND RNC_HAVE_OPENSSL AND RNC_PROFILE STREQUAL ""
        AND TARGET reticulum-c-node)
    find_program(RNC_BASH_MCU bash)
    if(RNC_BASH_MCU)
        add_executable(echo_client mcu/tests/echo_client.c)
        target_link_libraries(echo_client PRIVATE reticulum_c_host OpenSSL::Crypto)
        target_compile_options(echo_client PRIVATE -Wall -Wextra -Wpedantic -Werror)
        # the RNode device side against this project's host RNode adapter over a pty, with a
        # simulated LoRa peer; the radio sources are portable C, so no mcu profile is needed
        file(GLOB RNC_MCU_RADIO_SRCS ${CMAKE_SOURCE_DIR}/mcu/radio/*.c)
        add_executable(test_rnode_host mcu/tests/test_rnode_host.c ${RNC_MCU_RADIO_SRCS}
            mcu/tests/radio/lora_sim.c mcu/tests/radio/sx126x_model.c mcu/tests/radio/sx127x_model.c
            mcu/tests/radio/sim_board.c)
        target_include_directories(test_rnode_host PRIVATE mcu/radio mcu/tests)
        target_link_libraries(test_rnode_host PRIVATE reticulum_c_host OpenSSL::Crypto m)
        target_compile_options(test_rnode_host PRIVATE -Wall -Wextra -Wpedantic -Werror)
        add_executable(rnode_pty_device mcu/tests/rnode_pty_device.c ${RNC_MCU_RADIO_SRCS}
            mcu/tests/radio/lora_sim.c mcu/tests/radio/sx126x_model.c mcu/tests/radio/sx127x_model.c
            mcu/tests/radio/sim_board.c)
        target_include_directories(rnode_pty_device PRIVATE mcu/radio mcu/tests)
        target_link_libraries(rnode_pty_device PRIVATE m)
        target_compile_options(rnode_pty_device PRIVATE -Wall -Wextra -Wpedantic -Werror)
        add_test(NAME reticulum_mcu_rnode_host COMMAND test_rnode_host)
        set_tests_properties(reticulum_mcu_rnode_host PROPERTIES LABELS "mcu;pty" TIMEOUT 300)
        add_test(NAME reticulum_mcu_host COMMAND ${RNC_BASH_MCU} ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_host.sh
            ${CMAKE_SOURCE_DIR} $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:echo_client>)
        set_tests_properties(reticulum_mcu_host PROPERTIES LABELS "mcu;network;pty" TIMEOUT 600)
        # the application's unit tests (clock, link handling, network helpers), built
        # in their own mcu-profile build; no sockets, no node
        add_test(NAME reticulum_mcu_unit COMMAND ${RNC_BASH_MCU}
            ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_unit.sh ${CMAKE_SOURCE_DIR})
        set_tests_properties(reticulum_mcu_unit PROPERTIES LABELS mcu TIMEOUT 600)
        # the LoRa support: radio core, SX126x/SX127x drivers against the chip models, the
        # interface on a simulated shared channel, and the application over simulated LoRa
        add_test(NAME reticulum_mcu_radio COMMAND ${RNC_BASH_MCU}
            ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_radio.sh ${CMAKE_SOURCE_DIR})
        set_tests_properties(reticulum_mcu_radio PROPERTIES LABELS mcu TIMEOUT 900)
        # mutation checks: the tests above must fail when the header layout, the split
        # reassembly, the sync word, the airtime limiter ... are broken
        add_test(NAME reticulum_mcu_radio_mutations COMMAND ${RNC_BASH_MCU}
            ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_radio_mutations.sh ${CMAKE_SOURCE_DIR} ${CMAKE_C_COMPILER})
        set_tests_properties(reticulum_mcu_radio_mutations PROPERTIES LABELS "mcu;mutation" TIMEOUT 1800)
        # gateway mode: a reticulum-c-node reaches a board on a simulated LoRa segment
        # through the firmware logic in gateway mode (TCP side plus modelled radio)
        add_test(NAME reticulum_mcu_gateway COMMAND ${RNC_BASH_MCU} ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_gateway.sh
            ${CMAKE_SOURCE_DIR} $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:echo_client>)
        set_tests_properties(reticulum_mcu_gateway PROPERTIES LABELS "mcu;network" TIMEOUT 900)
        if(RNC_INTEROP_TESTS)
            # the on-air bit rate against what the unmodified reference RNodeInterface computes
            add_test(NAME reticulum_mcu_radio_reference COMMAND ${RNC_BASH_MCU}
                ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_radio_reference.sh ${CMAKE_SOURCE_DIR}
                ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
            set_tests_properties(reticulum_mcu_radio_reference PROPERTIES
                ENVIRONMENT "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                LABELS "mcu;reticulum_interop" SKIP_RETURN_CODE 77 TIMEOUT 300)
        endif()
        # the Wi-Fi provisioning tool: input validation and, where an NVS image generator
        # (pip, ESP-IDF or the Docker image) exists, the image contents (skipped otherwise)
        add_test(NAME reticulum_mcu_wifi_config COMMAND ${RNC_BASH_MCU}
            ${CMAKE_SOURCE_DIR}/mcu/tests/test_wifi_config.sh ${CMAKE_SOURCE_DIR})
        set_tests_properties(reticulum_mcu_wifi_config PROPERTIES LABELS mcu SKIP_RETURN_CODE 77 TIMEOUT 300)
        # the firmware logic over its Wi-Fi transport (TCP client, reconnect)
        add_test(NAME reticulum_mcu_tcp COMMAND ${RNC_BASH_MCU} ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_tcp.sh
            ${CMAKE_SOURCE_DIR} $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:echo_client>)
        set_tests_properties(reticulum_mcu_tcp PROPERTIES LABELS "mcu;network" TIMEOUT 600)
        if(RNC_INTEROP_TESTS)
            add_test(NAME reticulum_mcu_tcp_reference COMMAND ${RNC_BASH_MCU}
                ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_tcp.sh ${CMAKE_SOURCE_DIR}
                $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:echo_client>
                ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
            set_tests_properties(reticulum_mcu_tcp_reference PROPERTIES
                ENVIRONMENT "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                LABELS "mcu;reticulum_interop;network" TIMEOUT 600)
            add_test(NAME reticulum_mcu_rnode_reference COMMAND ${RNC_BASH_MCU}
                ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_rnode_reference.sh $<TARGET_FILE:rnode_pty_device>
                ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR} ${CMAKE_SOURCE_DIR}/mcu/tests/ref_rnode_driver.py)
            set_tests_properties(reticulum_mcu_rnode_reference PROPERTIES
                ENVIRONMENT "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                SKIP_RETURN_CODE 77 LABELS "mcu;reticulum_interop;pty" TIMEOUT 120)
            add_test(NAME reticulum_mcu_host_reference COMMAND ${RNC_BASH_MCU}
                ${CMAKE_SOURCE_DIR}/mcu/tests/mcu_host.sh ${CMAKE_SOURCE_DIR}
                $<TARGET_FILE:reticulum-c-node> $<TARGET_FILE:echo_client>
                ${Python3_EXECUTABLE} ${RNC_REFERENCE_DIR})
            set_tests_properties(reticulum_mcu_host_reference PROPERTIES
                ENVIRONMENT "PYTHONPATH=${RNC_REFERENCE_DIR}:${RNC_INTEROP_PYTHONPATH}"
                LABELS "mcu;reticulum_interop;network;pty" TIMEOUT 600)
        endif()
    endif()
endif()

# The listening tools stamp their announces at value 25 by default; the tests that run them use a cheap value
# (a test that wants another passes --stamp-value or sets the variable on its own command line).
if(BUILD_TESTING AND RNC_TOP_LEVEL)
    get_property(RNC_ALL_TESTS DIRECTORY PROPERTY TESTS)
    if(RNC_ALL_TESTS)
        set_property(TEST ${RNC_ALL_TESTS} APPEND PROPERTY ENVIRONMENT "RNC_STAMP_VALUE=8")
    endif()
endif()

# The version is repeated in library.json, idf_component.yml (root and components) and
# the fallback in mcu/app/rnc_mcu_app.h: a bump that misses one fails this test.
if(BUILD_TESTING AND RNC_TOP_LEVEL AND RNC_PROFILE STREQUAL "")
    find_program(RNC_SH_VERSION sh)
    if(RNC_SH_VERSION)
        add_test(NAME reticulum_version_consistency
            COMMAND ${RNC_SH_VERSION} ${CMAKE_SOURCE_DIR}/tests/test_version.sh ${CMAKE_SOURCE_DIR})
        set_tests_properties(reticulum_version_consistency PROPERTIES LABELS "version")
    endif()
endif()
