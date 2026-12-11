# ReactNativeFs for Linux: a static library for Layla's Linux host, which links it into the app
# and registers it (linux/app/Modules.cpp in the Layla repository). It builds against the host's
# module API (layla_host_api) and nothing else of the host.
add_library(react_native_fs_linux STATIC ReactNativeFs.cpp)
target_include_directories(react_native_fs_linux PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(react_native_fs_linux PUBLIC layla_host_api)
target_compile_options(react_native_fs_linux PRIVATE ${LAYLA_COMPILE_OPTIONS})
