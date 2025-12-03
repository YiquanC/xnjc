set(SOURCES
   main.cpp
   monitor/cpu_softirq_monitor.cpp
   monitor/cpu_load_monitor.cpp
   monitor/cpu_stat_monitor.cpp
   monitor/mem_monitor.cpp
   monitor/net_monitor.cpp
   utils/read_file.cpp
)

add_executable(monitor ${SOURCES})

# target_include_directories(monitor PUBLIC
#   ../include/..
# )
target_include_directories(monitor PUBLIC
  ${PROJECT_SOURCE_DIR}/test_monitor/include
  ${PROJECT_SOURCE_DIR}/rpc_manager
)

target_link_libraries(monitor
    PUBLIC
    monitor_proto
    client
    boost_system
    boost_chrono
)

# 添加内核模块的构建逻辑
set(KERNEL_MODULES
    cpu_load_monitor_kmod
    cpu_softirq_monitor_kmod
    cpu_stat_monitor_kmod
    mem_monitor_kmod
    net_monitor_kmod
)

# 定义内核模块的构建目标
set(MODULE_TARGETS)
foreach(MODULE ${KERNEL_MODULES})
    add_custom_target(${MODULE}_module
        COMMAND make -C /lib/modules/$(shell uname -r)/build M=${CMAKE_CURRENT_SOURCE_DIR} modules
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Building kernel module: ${MODULE}"
    )
    list(APPEND MODULE_TARGETS ${MODULE}_module)
endforeach()

# 定义所有内核模块的构建目标
add_custom_target(modules ALL DEPENDS ${MODULE_TARGETS})
