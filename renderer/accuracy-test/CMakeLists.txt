cmake_minimum_required(VERSION 3.26.0)
project(AccuracyVsBullet)

# Headless accuracy comparison (not a speed test) of our XPBD engine against
# Bullet3 for soft bodies and cloth. Writes timestamped reports to
# <repo>/tests/accuracy_results/. Separate target: does not affect TestApp.
add_executable(${PROJECT_NAME}
    main.cpp
    ${CMAKE_SOURCE_DIR}/test-app/src/XpbdSoftBodyApi.cpp
)
target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_20)
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/test-app/src
)
# Bullet is linked statically through the adapter (also gives the Bullet
# headers for the hand-built cloth); XPBD is loaded at runtime from its DLL.
target_link_libraries(${PROJECT_NAME} PRIVATE
    BulletSoftBodyAdapter
    soft_body_xpbd_params
    spdlog::spdlog
)
target_compile_definitions(${PROJECT_NAME} PRIVATE
    XPBD_ADAPTER_SOURCE_DLL="$<TARGET_FILE:soft_body_xpbd_adapter>"
    ACCURACY_RESULTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/accuracy_results"
)
add_dependencies(${PROJECT_NAME} soft_body_xpbd_adapter)
