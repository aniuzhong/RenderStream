set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /W3)
endif()

# ndisplay header-only library
add_library(ndisplay_gen INTERFACE)
target_include_directories(ndisplay_gen INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ndisplay_gen INTERFACE nlohmann_json::nlohmann_json)

# rs_client shared library (DLL)
add_library(rs_client SHARED
    client.cpp
    finder.cpp
    http.cpp
    tick.cpp
    tick_link.cpp
    cluster_driver.cpp
    UnrealCluster.cpp
    internal/UnrealClusterImpl.cpp
    internal/NdisplayBuilder.cpp
)
target_include_directories(rs_client PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/common
)
target_compile_definitions(rs_client PRIVATE RENDER_STREAM_CLIENT_EXPORTS)
target_link_libraries(rs_client PUBLIC
    nlohmann_json::nlohmann_json
    httplib::httplib
    asio::asio
    spdlog::spdlog
)
if(MSVC)
    target_link_libraries(rs_client PUBLIC ws2_32)
endif()

# -- Examples --------------------------------------------------------

add_executable(node_probe_example
    examples/node_probe_example.cpp
)
target_link_libraries(node_probe_example PRIVATE rs_client)

add_executable(single_4_viewports_example
    examples/single_4_viewports_example.cpp
    examples/camera_rig.cpp
)
target_link_libraries(single_4_viewports_example PRIVATE rs_client ndisplay_gen)

add_executable(cluster_example
    examples/cluster_example.cpp
    examples/camera_rig.cpp
)
target_link_libraries(cluster_example PRIVATE rs_client ndisplay_gen)

add_executable(UnrealCluster_example
    examples/UnrealCluster_example.cpp
)
target_link_libraries(UnrealCluster_example PRIVATE rs_client)

# -- Tests ------------------------------------------------------------

if(BUILD_TESTING)
    add_executable(finder_test
        test/finder_test.cpp
        finder.cpp
    )
    target_include_directories(finder_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    target_link_libraries(finder_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        asio::asio
    )
    add_executable(http_test
        test/http_test.cpp
        http.cpp
    )
    target_include_directories(http_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    target_link_libraries(http_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        httplib::httplib
    )
    add_executable(tick_test
        test/tick_test.cpp
        tick.cpp
    )
    target_include_directories(tick_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    target_link_libraries(tick_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        asio::asio
    )
    add_executable(tick_link_test
        test/tick_link_test.cpp
        tick_link.cpp
    )
    target_include_directories(tick_link_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    target_link_libraries(tick_link_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        asio::asio
    )
    add_executable(cluster_driver_test
        test/cluster_driver_test.cpp
        tick.cpp
        tick_link.cpp
        cluster_driver.cpp
    )
    target_include_directories(cluster_driver_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    target_link_libraries(cluster_driver_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        asio::asio
    )
    add_executable(UnrealCluster_test
        test/UnrealCluster_test.cpp
        UnrealCluster.cpp
        internal/UnrealClusterImpl.cpp
        internal/NdisplayBuilder.cpp
        finder.cpp
        http.cpp
        tick.cpp
        tick_link.cpp
        cluster_driver.cpp
    )
    target_include_directories(UnrealCluster_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/common
    )
    # UnrealCluster.cpp is compiled directly into this test executable, so its
    # exported API must be defined with dllexport (not dllimport) on MSVC.
    target_compile_definitions(UnrealCluster_test PRIVATE RENDER_STREAM_CLIENT_EXPORTS)
    target_link_libraries(UnrealCluster_test PRIVATE
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
        httplib::httplib
        asio::asio
    )
    if(MSVC)
        target_link_libraries(finder_test PRIVATE ws2_32)
        target_link_libraries(http_test PRIVATE ws2_32)
        target_link_libraries(tick_test PRIVATE ws2_32)
        target_link_libraries(tick_link_test PRIVATE ws2_32)
        target_link_libraries(cluster_driver_test PRIVATE ws2_32)
        target_link_libraries(UnrealCluster_test PRIVATE ws2_32)
    endif()
    catch_discover_tests(finder_test)
    catch_discover_tests(http_test)
    catch_discover_tests(tick_test)
    catch_discover_tests(tick_link_test)
    catch_discover_tests(cluster_driver_test)
    catch_discover_tests(UnrealCluster_test)
endif()
