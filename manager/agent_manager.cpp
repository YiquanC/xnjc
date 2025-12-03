#include "agent_manager.h"
#include <iostream>
#include <iomanip>
#include <sstream>
#include <ctime>
#include <mysql/mysql.h> // 需要安装mysql开发包
#include <map>

namespace manager {

namespace {
const char* MYSQL_HOST = "127.0.0.1";
const char* MYSQL_USER = "root";
const char* MYSQL_PASS = "your_password";
const char* MYSQL_DB   = "monitor_db";
const char* MYSQL_TABLE = "monitor_data";
}

AgentManager::AgentManager(const std::vector<std::string>& agent_addrs)
    : agent_addrs_(agent_addrs), running_(true) {
    for (const auto& addr : agent_addrs_) {
        rpc_clients_.emplace_back(std::make_unique<monitor::RpcClient>(addr));
    }
}

AgentManager::~AgentManager() {
    running_ = false;
    if (thread_ && thread_->joinable()) thread_->join();
}

void AgentManager::Start() {
    thread_ = std::make_unique<std::thread>(&AgentManager::FetchAndScoreLoop, this);
}

struct NetSample {
    double last_in_bytes = 0;
    double last_out_bytes = 0;
    std::chrono::system_clock::time_point last_time;
};
std::map<std::string, NetSample> net_samples;

struct TrendSample {
    double cpu_percent = 0;
    double load_avg_1 = 0;
    double mem_used_percent = 0;
    double net_in_rate = 0;
    double net_out_rate = 0;
    std::chrono::system_clock::time_point last_time;
};
std::map<std::string, TrendSample> trend_samples; // key: server_name

struct PerfSample {
    // 所有主表关键指标
    float cpu_percent = 0, usr_percent = 0, system_percent = 0, nice_percent = 0, idle_percent = 0;
    float io_wait_percent = 0, irq_percent = 0, soft_irq_percent = 0;
    float steal_percent = 0, guest_percent = 0, guest_nice_percent = 0;
    float load_avg_1 = 0, load_avg_3 = 0, load_avg_15 = 0;
    float mem_used_percent = 0, mem_total = 0, mem_free = 0, mem_avail = 0;
    float mem_swap_used = 0, mem_swap_total = 0, mem_commit = 0, mem_commit_limit = 0;
    float net_in_rate = 0, net_out_rate = 0, net_in_peak = 0, net_out_peak = 0;
    float net_in_drop_rate = 0, net_out_drop_rate = 0;
    float score = 0;
};
std::map<std::string, PerfSample> last_perf_samples; // key: server_name

void AgentManager::FetchAndScoreLoop() {
    while (running_) {
        for (size_t i = 0; i < rpc_clients_.size(); ++i) {
            monitor::proto::MonitorInfo info;
            rpc_clients_[i]->GetMonitorInfo(&info);
            std::string server_name = info.name();
            double score = CalcScore(info);
            auto now = std::chrono::system_clock::now();

            // 网络速率计算
            double net_in_rate = 0, net_out_rate = 0;
            if (info.net_info_size() > 0) {
                double in_bytes = info.net_info(0).rcv_bytes();
                double out_bytes = info.net_info(0).snd_bytes();
                auto it = net_samples.find(server_name);
                if (it != net_samples.end()) {
                    double seconds = std::chrono::duration<double>(now - it->second.last_time).count();
                    if (seconds > 0) {
                        net_in_rate = (in_bytes - it->second.last_in_bytes) / (1024.0 * 1024.0) / seconds;
                        net_out_rate = (out_bytes - it->second.last_out_bytes) / (1024.0 * 1024.0) / seconds;
                        if (net_in_rate < 0) net_in_rate = 0;
                        if (net_out_rate < 0) net_out_rate = 0;
                    }
                }
                net_samples[server_name] = {in_bytes, out_bytes, now};
            }

            // 当前采样
            PerfSample curr;
            if (info.cpu_stat_size() > 0) {
                const auto& cpu = info.cpu_stat(0);
                curr.cpu_percent = cpu.cpu_percent();
                curr.usr_percent = cpu.usr_percent();
                curr.system_percent = cpu.system_percent();
                curr.nice_percent = cpu.nice_percent();
                curr.idle_percent = cpu.idle_percent();
                curr.io_wait_percent = cpu.io_wait_percent();
                curr.irq_percent = cpu.irq_percent();
                curr.soft_irq_percent = cpu.soft_irq_percent();
                curr.steal_percent = cpu.steal_percent();
                curr.guest_percent = cpu.guest_percent();
                curr.guest_nice_percent = cpu.guest_nice_percent();
            }
            if (info.has_cpu_load()) {
                curr.load_avg_1 = info.cpu_load().load_avg_1();
                curr.load_avg_3 = info.cpu_load().load_avg_3();
                curr.load_avg_15 = info.cpu_load().load_avg_15();
            }
            if (info.has_mem_info()) {
                const auto& mem = info.mem_info();
                curr.mem_used_percent = mem.used_percent();
                curr.mem_total = mem.total();
                curr.mem_free = mem.free();
                curr.mem_avail = mem.avail();
                curr.mem_swap_used = mem.swap_used();
                curr.mem_swap_total = mem.swap_total();
                curr.mem_commit = mem.commit();
                curr.mem_commit_limit = mem.commit_limit();
            }
            curr.net_in_rate = net_in_rate;
            curr.net_out_rate = net_out_rate;
            curr.net_in_peak = 0; // 可根据历史最大值实现
            curr.net_out_peak = 0;
            curr.net_in_drop_rate = 0;
            curr.net_out_drop_rate = 0;
            curr.score = score;

            // 变化率计算（仅主表字段）
            PerfSample last = last_perf_samples[server_name];
            auto rate = [](float now, float last) -> float {
                if (last == 0) return 0;
                return (now - last) / last;
            };

            // 只为主表字段计算变化率
            float cpu_percent_rate = rate(curr.cpu_percent, last.cpu_percent);
            float usr_percent_rate = rate(curr.usr_percent, last.usr_percent);
            float system_percent_rate = rate(curr.system_percent, last.system_percent);
            float nice_percent_rate = rate(curr.nice_percent, last.nice_percent);
            float idle_percent_rate = rate(curr.idle_percent, last.idle_percent);
            float io_wait_percent_rate = rate(curr.io_wait_percent, last.io_wait_percent);
            float irq_percent_rate = rate(curr.irq_percent, last.irq_percent);
            float soft_irq_percent_rate = rate(curr.soft_irq_percent, last.soft_irq_percent);
            float steal_percent_rate = rate(curr.steal_percent, last.steal_percent);
            float guest_percent_rate = rate(curr.guest_percent, last.guest_percent);
            float guest_nice_percent_rate = rate(curr.guest_nice_percent, last.guest_nice_percent);
            float load_avg_1_rate = rate(curr.load_avg_1, last.load_avg_1);
            float load_avg_3_rate = rate(curr.load_avg_3, last.load_avg_3);
            float load_avg_15_rate = rate(curr.load_avg_15, last.load_avg_15);
            float mem_used_percent_rate = rate(curr.mem_used_percent, last.mem_used_percent);
            float mem_total_rate = rate(curr.mem_total, last.mem_total);
            float mem_free_rate = rate(curr.mem_free, last.mem_free);
            float mem_avail_rate = rate(curr.mem_avail, last.mem_avail);
            float mem_swap_used_rate = rate(curr.mem_swap_used, last.mem_swap_used);
            float mem_swap_total_rate = rate(curr.mem_swap_total, last.mem_swap_total);
            float mem_commit_rate = rate(curr.mem_commit, last.mem_commit);
            float mem_commit_limit_rate = rate(curr.mem_commit_limit, last.mem_commit_limit);
            float net_in_rate_rate = rate(curr.net_in_rate, last.net_in_rate);
            float net_out_rate_rate = rate(curr.net_out_rate, last.net_out_rate);
            float net_in_peak_rate = rate(curr.net_in_peak, last.net_in_peak);
            float net_out_peak_rate = rate(curr.net_out_peak, last.net_out_peak);
            float net_in_drop_rate_rate = rate(curr.net_in_drop_rate, last.net_in_drop_rate);
            float net_out_drop_rate_rate = rate(curr.net_out_drop_rate, last.net_out_drop_rate);
            float score_rate = rate(curr.score, last.score);

            last_perf_samples[server_name] = curr;

            std::lock_guard<std::mutex> lock(mtx_);
            agent_scores_[server_name] = AgentScore{info, score, now};
            WriteToMysql(server_name, agent_scores_[server_name], net_in_rate, net_out_rate,
                cpu_percent_rate, usr_percent_rate, system_percent_rate, nice_percent_rate, idle_percent_rate,
                io_wait_percent_rate, irq_percent_rate, soft_irq_percent_rate, steal_percent_rate, guest_percent_rate, guest_nice_percent_rate,
                load_avg_1_rate, load_avg_3_rate, load_avg_15_rate,
                mem_used_percent_rate, mem_total_rate, mem_free_rate, mem_avail_rate,
                /* 移除 mem_swap_used_rate, mem_swap_total_rate, mem_commit_rate, mem_commit_limit_rate, */
                net_in_rate_rate, net_out_rate_rate, net_in_peak_rate, net_out_peak_rate,
                net_in_drop_rate_rate, net_out_drop_rate_rate, score_rate
            );
        }
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
}

// 简单评分函数，可根据业务调整权重
double AgentManager::CalcScore(const monitor::proto::MonitorInfo& info) {
    // 权重
    const double cpu_weight = 0.4;
    const double load_weight = 0.3;
    const double mem_weight = 0.2;
    const double net_recv_weight = 0.05;
    const double net_send_weight = 0.05;

    // 指标
    double cpu_percent = 0;
    double load_avg_1 = 0;
    double mem_percent = 0;
    double net_recv_rate = 0;
    double net_send_rate = 0;
    int cpu_cores = 1; // 默认1核，避免除0

    // CPU整体使用率
    if (info.cpu_stat_size() > 0) {
        cpu_percent = info.cpu_stat(0).cpu_percent();
        cpu_cores = info.cpu_stat_size();
    }
    // 1分钟负载
    if (info.has_cpu_load()) {
        load_avg_1 = info.cpu_load().load_avg_1();
    }
    // 内存使用率
    if (info.has_mem_info()) {
        mem_percent = info.mem_info().used_percent();
    }
    // 网络速率（假设net_info第一个为主网卡，实际可遍历所有网卡求和/取最大）
    if (info.net_info_size() > 0) {
        net_recv_rate = info.net_info(0).rcv_bytes(); // 这里应为速率，需结合前后两次采样计算
        net_send_rate = info.net_info(0).snd_bytes();
        // 实际项目应存储上一次采样值和时间，计算速率（本示例假设已是速率）
    }

    // 归一化（反向归一化，越小越好，分数越高）
    double cpu_score = 1.0 - cpu_percent / 100.0;
    if (cpu_score < 0) cpu_score = 0;
    double load_score = 1.0 - (load_avg_1 / cpu_cores);
    if (load_score < 0) load_score = 0;
    double mem_score = 1.0 - mem_percent / 100.0;
    if (mem_score < 0) mem_score = 0;
    // 假设最大带宽为1Gbps=125000000B/s
    const double max_bandwidth = 125000000.0;
    double net_recv_score = 1.0 - net_recv_rate / max_bandwidth;
    if (net_recv_score < 0) net_recv_score = 0;
    double net_send_score = 1.0 - net_send_rate / max_bandwidth;
    if (net_send_score < 0) net_send_score = 0;

    // 加权求和
    double score = cpu_score * cpu_weight +
                   load_score * load_weight +
                   mem_score * mem_weight +
                   net_recv_score * net_recv_weight +
                   net_send_score * net_send_weight;

    // 转为百分制
    score *= 100.0;
    if (score < 0) score = 0;
    if (score > 100) score = 100;
    return score;
}

// 伪代码，实际需用MySQL C/C++ API实现
void AgentManager::WriteToMysql(const std::string& server_name, const AgentScore& agent_score,
    // 变化率参数
    float mem_used_percent_rate, float total_rate, float free_rate, float avail_rate,
    float send_rate_rate, float rcv_rate_rate,
    float cpu_percent_rate, float usr_percent_rate, float system_percent_rate, float nice_percent_rate, float idle_percent_rate,
    float io_wait_percent_rate, float irq_percent_rate, float soft_irq_percent_rate, float load_avg_1_rate, float load_avg_3_rate, float load_avg_15_rate
) {
    MYSQL *conn = mysql_init(NULL);
    if (!conn) {
        std::cerr << "mysql_init failed\n";
        return;
    }
    if (!mysql_real_connect(conn, MYSQL_HOST, MYSQL_USER, MYSQL_PASS, MYSQL_DB, 0, NULL, 0)) {
        std::cerr << "mysql_real_connect failed: " << mysql_error(conn) << "\n";
        mysql_close(conn);
        return;
    }

    // 时间戳转字符串
    std::time_t t = std::chrono::system_clock::to_time_t(agent_score.timestamp);
    std::tm tm_time;
#ifdef _WIN32
    localtime_s(&tm_time, &t);
#else
    localtime_r(&t, &tm_time);
#endif
    char time_buf[32];
    std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm_time);

    // 取指标
    float total = 0, free = 0, avail = 0, send_rate = 0, rcv_rate = 0, score = agent_score.score;
    float cpu_percent = 0, usr_percent = 0, system_percent = 0, nice_percent = 0, idle_percent = 0;
    float io_wait_percent = 0, irq_percent = 0, soft_irq_percent = 0;
    float load_avg_1 = 0, load_avg_3 = 0, load_avg_15 = 0, mem_used_percent = 0;
    if (agent_score.info.has_mem_info()) {
        const auto& mem = agent_score.info.mem_info();
        total = mem.total();
        free = mem.free();
        avail = mem.avail();
        mem_used_percent = mem.used_percent();
    }
    if (agent_score.info.net_info_size() > 0) {
        // send_rate/rcv_rate 单位转换为 kB/s
        send_rate = agent_score.info.net_info(0).snd_bytes() / 1024.0;
        rcv_rate = agent_score.info.net_info(0).rcv_bytes() / 1024.0;
    }
    if (agent_score.info.cpu_stat_size() > 0) {
        const auto& cpu = agent_score.info.cpu_stat(0);
        cpu_percent = cpu.cpu_percent();
        usr_percent = cpu.usr_percent();
        system_percent = cpu.system_percent();
        nice_percent = cpu.nice_percent();
        idle_percent = cpu.idle_percent();
        io_wait_percent = cpu.io_wait_percent();
        irq_percent = cpu.irq_percent();
        soft_irq_percent = cpu.soft_irq_percent();
    }
    if (agent_score.info.has_cpu_load()) {
        load_avg_1 = agent_score.info.cpu_load().load_avg_1();
        load_avg_3 = agent_score.info.cpu_load().load_avg_3();
        load_avg_15 = agent_score.info.cpu_load().load_avg_15();
    }

    std::ostringstream oss;
    oss << "INSERT INTO server_performance "
        << "(server_name, total, free, avail, send_rate, rcv_rate, score, "
        << "cpu_percent, usr_percent, system_percent, nice_percent, idle_percent, io_wait_percent, irq_percent, soft_irq_percent, "
        << "load_avg_1, load_avg_3, load_avg_15, mem_used_percent, "
        << "mem_used_percent_rate, total_rate, free_rate, avail_rate, send_rate_rate, rcv_rate_rate, "
        << "cpu_percent_rate, usr_percent_rate, system_percent_rate, nice_percent_rate, idle_percent_rate, "
        << "io_wait_percent_rate, irq_percent_rate, soft_irq_percent_rate, "
        << "load_avg_1_rate, load_avg_3_rate, load_avg_15_rate, timestamp) VALUES ('"
        << server_name << "',"
        << total << "," << free << "," << avail << "," << send_rate << "," << rcv_rate << "," << score << ","
        << cpu_percent << "," << usr_percent << "," << system_percent << "," << nice_percent << "," << idle_percent << "," << io_wait_percent << "," << irq_percent << "," << soft_irq_percent << ","
        << load_avg_1 << "," << load_avg_3 << "," << load_avg_15 << "," << mem_used_percent << ","
        << mem_used_percent_rate << "," << total_rate << "," << free_rate << "," << avail_rate << "," << send_rate_rate << "," << rcv_rate_rate << ","
        << cpu_percent_rate << "," << usr_percent_rate << "," << system_percent_rate << "," << nice_percent_rate << "," << idle_percent_rate << ","
        << io_wait_percent_rate << "," << irq_percent_rate << "," << soft_irq_percent_rate << ","
        << load_avg_1_rate << "," << load_avg_3_rate << "," << load_avg_15_rate << ",'"
        << time_buf << "')";
    mysql_query(conn, oss.str().c_str());

    // 网络详细表插入（仅插入速率和速率变化率字段，单位转换为KB/s和个/s）
    for (int i = 0; i < agent_score.info.net_info_size(); ++i) {
        const auto& net = agent_score.info.net_info(i);
        std::string net_name = net.name();

        // 速率计算（单位：KB/s、个/s）
        float rcv_bytes_rate = net.rcv_bytes() / 1024.0f;
        float rcv_packets_rate = static_cast<float>(net.rcv_packets());
        float snd_bytes_rate = net.snd_bytes() / 1024.0f;
        float snd_packets_rate = static_cast<float>(net.snd_packets());

        // 上一次采样缓存
        struct NetRateSample {
            float rcv_bytes_rate = 0, rcv_packets_rate = 0, snd_bytes_rate = 0, snd_packets_rate = 0;
        };
        static std::map<std::string, std::map<std::string, NetRateSample>> last_net_rate_samples;

        NetRateSample last = last_net_rate_samples[server_name][net_name];
        auto rate = [](float now, float last) -> float { if (last == 0) return 0; return (now - last) / last; };

        float rcv_bytes_rate_rate = rate(rcv_bytes_rate, last.rcv_bytes_rate);
        float rcv_packets_rate_rate = rate(rcv_packets_rate, last.rcv_packets_rate);
        float snd_bytes_rate_rate = rate(snd_bytes_rate, last.snd_bytes_rate);
        float snd_packets_rate_rate = rate(snd_packets_rate, last.snd_packets_rate);

        last_net_rate_samples[server_name][net_name] = {rcv_bytes_rate, rcv_packets_rate, snd_bytes_rate, snd_packets_rate};

        std::ostringstream net_sql;
        net_sql << "INSERT INTO server_net_detail "
                << "(server_name, net_name, rcv_bytes_rate, rcv_packets_rate, snd_bytes_rate, snd_packets_rate, "
                << "rcv_bytes_rate_rate, rcv_packets_rate_rate, snd_bytes_rate_rate, snd_packets_rate_rate, timestamp) VALUES ('"
                << server_name << "','"
                << net_name << "',"
                << rcv_bytes_rate << ","
                << rcv_packets_rate << ","
                << snd_bytes_rate << ","
                << snd_packets_rate << ","
                << rcv_bytes_rate_rate << ","
                << rcv_packets_rate_rate << ","
                << snd_bytes_rate_rate << ","
                << snd_packets_rate_rate << ",'"
                << time_buf << "')";
        mysql_query(conn, net_sql.str().c_str());
    }

    // 内存详细表插入（严格按表设计插入所有原始字段和变化率字段，单位GB/GB/s）
    if (agent_score.info.has_mem_info()) {
        const auto& mem = agent_score.info.mem_info();
        MemDetailSample curr;
        curr.total = mem.total();
        curr.free = mem.free();
        curr.avail = mem.avail();
        curr.buffers = mem.buffers();
        curr.cached = mem.cached();
        curr.swap_cached = mem.swap_cached();
        curr.active = mem.active();
        curr.inactive = mem.inactive();
        curr.active_anon = mem.active_anon();
        curr.inactive_anon = mem.inactive_anon();
        curr.active_file = mem.active_file();
        curr.inactive_file = mem.inactive_file();
        curr.dirty = mem.dirty();
        curr.writeback = mem.writeback();
        curr.anon_pages = mem.anon_pages();
        curr.mapped = mem.mapped();
        curr.kreclaimable = mem.kreclaimable();
        curr.sreclaimable = mem.sreclaimable();
        curr.sunreclaim = mem.sunreclaim();

        MemDetailSample last = last_mem_detail_samples[server_name];
        auto rate = [](double now, double last) -> float { if (last == 0) return 0; return (now - last) / last; };

        float total_rate = rate(curr.total, last.total);
        float free_rate = rate(curr.free, last.free);
        float avail_rate = rate(curr.avail, last.avail);
        float buffers_rate = rate(curr.buffers, last.buffers);
        float cached_rate = rate(curr.cached, last.cached);
        float swap_cached_rate = rate(curr.swap_cached, last.swap_cached);
        float active_rate = rate(curr.active, last.active);
        float inactive_rate = rate(curr.inactive, last.inactive);
        float active_anon_rate = rate(curr.active_anon, last.active_anon);
        float inactive_anon_rate = rate(curr.inactive_anon, last.inactive_anon);
        float active_file_rate = rate(curr.active_file, last.active_file);
        float inactive_file_rate = rate(curr.inactive_file, last.inactive_file);
        float dirty_rate = rate(curr.dirty, last.dirty);
        float writeback_rate = rate(curr.writeback, last.writeback);
        float anon_pages_rate = rate(curr.anon_pages, last.anon_pages);
        float mapped_rate = rate(curr.mapped, last.mapped);
        float kreclaimable_rate = rate(curr.kreclaimable, last.kreclaimable);
        float sreclaimable_rate = rate(curr.sreclaimable, last.sreclaimable);
        float sunreclaim_rate = rate(curr.sunreclaim, last.sunreclaim);

        last_mem_detail_samples[server_name] = curr;

        std::ostringstream mem_sql;
        mem_sql << "INSERT INTO server_mem_detail "
                << "(server_name, total, free, avail, buffers, cached, swap_cached, active, inactive, active_anon, inactive_anon, "
                << "active_file, inactive_file, dirty, writeback, anon_pages, mapped, kreclaimable, sreclaimable, sunreclaim, "
                << "total_rate, free_rate, avail_rate, buffers_rate, cached_rate, swap_cached_rate, active_rate, inactive_rate, "
                << "active_anon_rate, inactive_anon_rate, active_file_rate, inactive_file_rate, dirty_rate, writeback_rate, "
                << "anon_pages_rate, mapped_rate, kreclaimable_rate, sreclaimable_rate, sunreclaim_rate, timestamp) VALUES ('"
                << server_name << "',"
                << curr.total << ","
                << curr.free << ","
                << curr.avail << ","
                << curr.buffers << ","
                << curr.cached << ","
                << curr.swap_cached << ","
                << curr.active << ","
                << curr.inactive << ","
                << curr.active_anon << ","
                << curr.inactive_anon << ","
                << curr.active_file << ","
                << curr.inactive_file << ","
                << curr.dirty << ","
                << curr.writeback << ","
                << curr.anon_pages << ","
                << curr.mapped << ","
                << curr.kreclaimable << ","
                << curr.sreclaimable << ","
                << curr.sunreclaim << ","
                << total_rate << ","
                << free_rate << ","
                << avail_rate << ","
                << buffers_rate << ","
                << cached_rate << ","
                << swap_cached_rate << ","
                << active_rate << ","
                << inactive_rate << ","
                << active_anon_rate << ","
                << inactive_anon_rate << ","
                << active_file_rate << ","
                << inactive_file_rate << ","
                << dirty_rate << ","
                << writeback_rate << ","
                << anon_pages_rate << ","
                << mapped_rate << ","
                << kreclaimable_rate << ","
                << sreclaimable_rate << ","
                << sunreclaim_rate << ",'"
                << time_buf << "')";
        mysql_query(conn, mem_sql.str().c_str());
    }

    // 软中断详细表插入（严格按表设计插入所有速率和变化率字段）
    for (int i = 0; i < agent_score.info.soft_irq_size(); ++i) {
        const auto& irq = agent_score.info.soft_irq(i);
        std::string cpu_name = irq.cpu();

        // 速率字段
        int64_t hi = irq.hi();
        int64_t timer = irq.timer();
        int64_t net_tx = irq.net_tx();
        int64_t net_rx = irq.net_rx();
        int64_t block = irq.block();
        int64_t irq_poll = irq.irq_poll();
        int64_t tasklet = irq.tasklet();
        int64_t sched = irq.sched();
        int64_t hrtimer = irq.hrtimer();
        int64_t rcu = irq.rcu();

        // 上一次采样缓存
        struct SoftIrqRateSample {
            int64_t hi = 0, timer = 0, net_tx = 0, net_rx = 0, block = 0, irq_poll = 0, tasklet = 0, sched = 0, hrtimer = 0, rcu = 0;
        };
        static std::map<std::string, std::map<std::string, SoftIrqRateSample>> last_softirq_rate_samples;

        SoftIrqRateSample last = last_softirq_rate_samples[server_name][cpu_name];
        auto rate = [](int64_t now, int64_t last) -> float { if (last == 0) return 0; return float(now - last) / last; };

        float hi_rate = rate(hi, last.hi);
        float timer_rate = rate(timer, last.timer);
        float net_tx_rate = rate(net_tx, last.net_tx);
        float net_rx_rate = rate(net_rx, last.net_rx);
        float block_rate = rate(block, last.block);
        float irq_poll_rate = rate(irq_poll, last.irq_poll);
        float tasklet_rate = rate(tasklet, last.tasklet);
        float sched_rate = rate(sched, last.sched);
        float hrtimer_rate = rate(hrtimer, last.hrtimer);
        float rcu_rate = rate(rcu, last.rcu);

        last_softirq_rate_samples[server_name][cpu_name] = {hi, timer, net_tx, net_rx, block, irq_poll, tasklet, sched, hrtimer, rcu};

        std::ostringstream irq_sql;
        irq_sql << "INSERT INTO server_softirq_detail "
                << "(server_name, cpu_name, hi, timer, net_tx, net_rx, block, irq_poll, tasklet, sched, hrtimer, rcu, "
                << "hi_rate, timer_rate, net_tx_rate, net_rx_rate, block_rate, irq_poll_rate, tasklet_rate, sched_rate, hrtimer_rate, rcu_rate, timestamp) VALUES ('"
                << server_name << "','"
                << cpu_name << ","
                << hi << "," << timer << "," << net_tx << "," << net_rx << "," << block << "," << irq_poll << "," << tasklet << "," << sched << "," << hrtimer << "," << rcu << ","
                << hi_rate << "," << timer_rate << "," << net_tx_rate << "," << net_rx_rate << "," << block_rate << "," << irq_poll_rate << "," << tasklet_rate << "," << sched_rate << "," << hrtimer_rate << "," << rcu_rate << ",'"
                << time_buf << "')";
        mysql_query(conn, irq_sql.str().c_str());
    }

    // 磁盘详细表插入（严格按表设计插入所有原始字段和变化率字段，单位GB/GB/s）
    for (int i = 0; i < agent_score.info.disk_info_size(); ++i) {
        const auto& disk = agent_score.info.disk_info(i);
        std::string disk_name = disk.name();

        // 上一次采样缓存
        struct DiskRateSample {
            double read_bytes_per_sec = 0, write_bytes_per_sec = 0;
            double read_iops = 0, write_iops = 0;
            double avg_read_latency_ms = 0, avg_write_latency_ms = 0;
            double util_percent = 0;
        };
        static std::map<std::string, std::map<std::string, DiskRateSample>> last_disk_rate_samples;

        DiskRateSample last = last_disk_rate_samples[server_name][disk_name];
        auto rate = [](double now, double last) -> double { if (last == 0) return 0; return (now - last) / last; };

        double read_bytes_per_sec_rate = rate(disk.read_bytes_per_sec(), last.read_bytes_per_sec);
        double write_bytes_per_sec_rate = rate(disk.write_bytes_per_sec(), last.write_bytes_per_sec);
        double read_iops_rate = rate(disk.read_iops(), last.read_iops);
        double write_iops_rate = rate(disk.write_iops(), last.write_iops);
        double avg_read_latency_ms_rate = rate(disk.avg_read_latency_ms(), last.avg_read_latency_ms);
        double avg_write_latency_ms_rate = rate(disk.avg_write_latency_ms(), last.avg_write_latency_ms);
        double util_percent_rate = rate(disk.util_percent(), last.util_percent);

        last_disk_rate_samples[server_name][disk_name] = {
            disk.read_bytes_per_sec(), disk.write_bytes_per_sec(),
            disk.read_iops(), disk.write_iops(),
            disk.avg_read_latency_ms(), disk.avg_write_latency_ms(),
            disk.util_percent()
        };

        std::ostringstream disk_sql;
        disk_sql << "INSERT INTO server_disk_detail "
                 << "(server_name, disk_name, reads, writes, sectors_read, sectors_written, read_time_ms, write_time_ms, io_in_progress, io_time_ms, weighted_io_time_ms, "
                 << "read_bytes_per_sec, write_bytes_per_sec, read_iops, write_iops, avg_read_latency_ms, avg_write_latency_ms, util_percent, "
                 << "read_bytes_per_sec_rate, write_bytes_per_sec_rate, read_iops_rate, write_iops_rate, avg_read_latency_ms_rate, avg_write_latency_ms_rate, util_percent_rate, timestamp) VALUES ('"
                 << server_name << "','"
                 << disk_name << "',"
                 << disk.reads() << "," << disk.writes() << "," << disk.sectors_read() << "," << disk.sectors_written() << ","
                 << disk.read_time_ms() << "," << disk.write_time_ms() << "," << disk.io_in_progress() << "," << disk.io_time_ms() << "," << disk.weighted_io_time_ms() << ","
                 << disk.read_bytes_per_sec() << "," << disk.write_bytes_per_sec() << "," << disk.read_iops() << "," << disk.write_iops() << ","
                 << disk.avg_read_latency_ms() << "," << disk.avg_write_latency_ms() << "," << disk.util_percent() << ","
                 << read_bytes_per_sec_rate << "," << write_bytes_per_sec_rate << "," << read_iops_rate << "," << write_iops_rate << ","
                 << avg_read_latency_ms_rate << "," << avg_write_latency_ms_rate << "," << util_percent_rate << ",'"
                 << time_buf << "')";
        mysql_query(conn, disk_sql.str().c_str());
    }

    mysql_close(conn);
}

} // namespace manager
                << net_tx_rate << ","
                << net_rx_rate << ","
                << block_rate << ","
                << irq_poll_rate << ","
                << tasklet_rate << ","
                << sched_rate << ","
                << hrtimer_rate << ","
                << rcu_rate << ",'"
                << time_buf << "')";
        mysql_query(conn, irq_sql.str().c_str());
    }

    mysql_close(conn);
}

} // namespace manager
                << cpu_name << ","
                << curr.hi << ","
                << curr.timer << ","
                << curr.net_tx << ","
                << curr.net_rx << ","
                << curr.block << ","
                << curr.irq_poll << ","
                << curr.tasklet << ","
                << curr.sched << ","
                << curr.hrtimer << ","
                << curr.rcu << ","
                << hi_rate << ","
                << timer_rate << ","
                << net_tx_rate << ","
                << net_rx_rate << ","
                << block_rate << ","
                << irq_poll_rate << ","
                << tasklet_rate << ","
                << sched_rate << ","
                << hrtimer_rate << ","
                << rcu_rate << ",'"
                << time_buf << "')";
        mysql_query(conn, irq_sql.str().c_str());
    }

    mysql_close(conn);
}

} // namespace manager
