#include "monitor/cpu_load_monitor.h"
#include "monitor_info.grpc.pb.h"
#include "monitor_info.pb.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>

namespace monitor {
void CpuLoadMonitor::UpdateOnce(monitor::proto::MonitorInfo* monitor_info) {
    int fd = open("/dev/cpu_load_monitor", O_RDONLY);
    if (fd < 0) return;

    size_t load_size = sizeof(struct cpu_load);
    void* addr = mmap(nullptr, load_size, PROT_READ, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        close(fd);
        return;
    }

    struct cpu_load info;
    memcpy(&info, addr, load_size);

    auto cpu_load_msg = monitor_info->mutable_cpu_load();
    cpu_load_msg->set_load_avg_1(info.load_avg_1);
    cpu_load_msg->set_load_avg_3(info.load_avg_3);
    cpu_load_msg->set_load_avg_15(info.load_avg_15);

    munmap(addr, load_size);
    close(fd);
}
}  // namespace monitor