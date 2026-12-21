#include "i18n.h"

#include <stddef.h>
#include <string.h>

/*
 * Bilingual string table (architecture section 7).
 * Keep zh and en entries for every key used by the CLI and UI labels.
 */

typedef struct {
    const char *key;
    const char *zh;
    const char *en;
} i18n_entry_t;

static const i18n_entry_t k_entries[] = {
    /* Version / help */
    {"version.suffix", "", ""},
    {"help.usage", "用法：mtrtool [选项] [子命令]", "Usage: mtrtool [options] [command]"},
    {"help.commands", "子命令：", "Commands:"},
    {"help.cmd.tui", "启动终端仪表盘（默认）", "Start the terminal dashboard (default)"},
    {"help.cmd.watch", "以常驻告警模式运行（v0.3 实现；可由 systemd 用户服务托管）",
     "Run as a background alert daemon (v0.3; for a systemd user service)"},
    {"help.cmd.test_feishu", "向已配置的飞书 webhook 发送测试消息（v0.3 实现）",
     "Send a test message to the configured Feishu webhook (v0.3)"},
    {"help.options", "选项：", "Options:"},
    {"help.opt.help", "显示本帮助并退出", "Show this help and exit"},
    {"help.opt.version", "显示版本并退出", "Show version and exit"},
    {"help.opt.lang", "设置界面语言（zh 或 en，默认 zh）",
     "Set display language (zh or en, default zh)"},
    {"help.opt.config", "配置文件路径（默认 ~/.config/mtrtool/config.ini）",
     "Config file path (default ~/.config/mtrtool/config.ini)"},
    {"help.examples", "示例：", "Examples:"},
    {"help.ex.1", "mtrtool                      # 启动 TUI（默认）",
     "mtrtool                      # start the TUI (default)"},
    {"help.ex.2", "mtrtool tui --lang en        # 英文界面",
     "mtrtool tui --lang en        # English UI"},
    {"help.ex.3", "mtrtool watch --config ~/.config/mtrtool/config.ini  # 常驻告警",
     "mtrtool watch --config ~/.config/mtrtool/config.ini  # alert daemon"},
    {"help.ex.4", "mtrtool test-feishu          # 测试飞书 webhook",
     "mtrtool test-feishu          # test Feishu webhook"},

    /* CLI errors and stub messages */
    {"error.unknown_option", "mtrtool: 未知选项：%s\n", "mtrtool: unknown option: %s\n"},
    {"error.missing_value", "mtrtool: 选项缺少参数：%s\n",
     "mtrtool: option requires a value: %s\n"},
    {"error.invalid_lang", "mtrtool: 不支持的语言：%s（可选 zh 或 en）\n",
     "mtrtool: unsupported language: %s (expected zh or en)\n"},
    {"error.unknown_command", "mtrtool: 未知子命令：%s\n",
     "mtrtool: unknown command: %s\n"},
    {"error.unexpected_arg", "mtrtool: 多余的参数：%s\n",
     "mtrtool: unexpected argument: %s\n"},
    {"error.config_load", "mtrtool: 配置加载失败：%s\n",
     "mtrtool: failed to load config: %s\n"},
    {"error.runtime", "mtrtool: 执行失败：%s\n", "mtrtool: execution failed: %s\n"},
    {"error.notty", "mtrtool: 交互式 TUI 需要在真实终端（TTY）中运行。\n",
     "mtrtool: the interactive TUI must run in a real terminal (TTY).\n"},
    {"error.term_dumb",
     "mtrtool: 当前 TERM=dumb 不受支持，请使用支持 ANSI/UTF-8 的终端。\n",
     "mtrtool: TERM=dumb is not supported; use a terminal supporting ANSI/UTF-8.\n"},
    {"error.no_utf8",
     "mtrtool: 当前终端字符编码不是 UTF-8；请设置 LC_ALL=C.UTF-8 或 en_US.UTF-8 后重试。\n",
     "mtrtool: the current locale charset is not UTF-8; set LC_ALL=C.UTF-8 or en_US.UTF-8 and retry.\n"},
    {"error.terminfo",
     "mtrtool: 无法加载终端类型 '%s' 的 terminfo，请检查 TERM 设置。\n",
     "mtrtool: cannot load terminfo for terminal type '%s'; check TERM.\n"},
    {"stub.not_implemented",
     "mtrtool: 子命令 '%s' 尚未实现（计划于 v0.3 实现）。\n",
     "mtrtool: subcommand '%s' is not implemented yet (planned for v0.3).\n"},

    /* Basic labels */
    {"common.na", "--", "--"},
    {"label.cpu", "CPU 利用率", "CPU Usage"},
    {"label.memory", "内存", "Memory"},
    {"label.mem_used", "内存使用量", "Memory Used"},
    {"label.mem_pct", "内存利用率", "Memory Usage"},
    {"label.swap", "Swap", "Swap"},
    {"label.swap_used", "Swap 使用量", "Swap Used"},
    {"label.swap_pct", "Swap 利用率", "Swap Usage"},
    {"label.gpu", "GPU", "GPU"},
    {"label.gpu.none", "未检测到 GPU", "No GPU detected"},
    {"label.net.public_tx", "公网出带宽", "Public TX"},
    {"label.net.internal_tx", "内网出带宽", "Internal TX"},
    {"label.disk.usage", "磁盘使用", "Disk Usage"},
    {"label.disk.read", "磁盘读", "Disk Read"},
    {"label.disk.write", "磁盘写", "Disk Write"},
    {"label.io.await", "IO 等待", "IO Await"},
    {"label.io.svctm", "IO 服务时间", "IO Svctm"},
    {"label.io.busy", "IO 繁忙", "IO Busy"},
    {"label.io.busy.overview", "IO 繁忙(最高盘)", "IO Busy (max disk)"},
    {"page.overview", "总览", "Overview"},
    {"page.services", "服务", "Services"},
    {"page.disk", "磁盘详情", "Disk Details"},
    {"table.service", "服务", "Service"},
    {"table.tasks", "任务", "Tasks"},
    {"table.cpu", "%CPU", "%CPU"},
    {"table.memory", "内存", "Memory"},
    {"table.input", "输入/s", "Input/s"},
    {"table.output", "输出/s", "Output/s"},

    /* TUI status, footer and help */
    {"status.lang", "语言", "Lang"},
    {"status.window", "窗口", "Window"},
    {"status.state", "状态", "State"},
    {"status.running", "运行中", "Running"},
    {"status.paused", "已暂停", "PAUSED"},
    {"status.sort", "排序", "Sort"},
    {"status.page", "页", "Page"},
    {"lang.zh", "中文 (zh)", "中文 (zh)"},
    {"lang.en", "English (en)", "English (en)"},
    {"sort.cpu", "%CPU", "%CPU"},
    {"sort.memory", "内存", "Memory"},
    {"sort.io", "IO", "IO"},
    {"keys.hint",
     "1/2/3 页面  ←/→ 窗口  l 语言  p 暂停  r 重置  ? 帮助  q 退出",
     "1/2/3 Page  ←/→ Window  l Lang  p Pause  r Reset  ? Help  q Quit"},
    {"help.title", "mtrtool 帮助", "mtrtool Help"},
    {"help.key.page", "1/2/3  切换页面（总览 / 服务 / 磁盘详情）",
     "1/2/3  Switch page (Overview / Services / Disk Details)"},
    {"help.key.window", "←/→  切换时间窗口（60s / 5min / 15min）",
     "←/→  Switch time window (60s / 5min / 15min)"},
    {"help.key.scroll", "↑/↓  滚动或选择条目（服务页选择行）",
     "↑/↓  Scroll or select (services row)"},
    {"help.key.lang", "l  切换界面语言（中文 / English）",
     "l  Toggle interface language (Chinese / English)"},
    {"help.key.pause", "p  暂停 / 恢复采样与刷新",
     "p  Pause / resume sampling and refresh"},
    {"help.key.reset", "r  清空历史并重建采样基线",
     "r  Clear history and rebuild sampling baselines"},
    {"help.key.sort", "c/m/i  服务按 %CPU / 内存 / IO 排序",
     "c/m/i  Sort services by %CPU / Memory / IO"},
    {"help.key.help", "?  显示本帮助（↑/↓ 滚动，其他键关闭）",
     "?  Show this help (↑/↓ scroll, any other key closes)"},
    {"help.key.quit", "q  退出并恢复终端", "q  Quit and restore the terminal"},
    {"help.source", "数据来源：/proc、/sys、/sys/fs/cgroup（cgroup v2）",
     "Data sources: /proc, /sys, /sys/fs/cgroup (cgroup v2)"},
    {"help.net.note",
     "公网/内网出带宽按配置接口统计（默认 eth0 / tailscale0）：单物理网卡 eth0 同时承载 VPC/公网/Tailscale 外层流量，概览标签显示配置接口。",
     "Public/Internal TX Mbps are measured per configured interface (default eth0 / tailscale0); the single physical NIC eth0 carries VPC/public/Tailscale outer traffic, and overview labels show the configured interfaces."},
    {"help.net.public_list", "生效公网接口：%s", "Effective public interfaces: %s"},
    {"help.net.internal_list", "生效内网接口：%s", "Effective internal interfaces: %s"},
    {"help.disk.note",
     "概览 IO 繁忙取各物理盘 busy% 最大值（0-100）；页 3 的忙闲/等待按每块物理盘单独计算。",
     "Overview IO Busy is the maximum per-disk busy% (0-100); page 3 shows each physical disk's busy/await values separately."},
    {"help.close", "↑/↓ 滚动帮助；按任意键关闭（↑/↓ 除外）",
     "↑/↓ scroll help; any other key closes"},

    /* Page placeholders */
    {"services.empty", "暂无活跃服务（cgroup v2 无数据或不可读）",
     "No active services (cgroup v2 unavailable or empty)"},
    {"disk.empty", "暂无磁盘 IO 数据", "No disk IO data available"},
    {"disk.label", "磁盘", "Disk"},
    {"mount.empty", "暂无挂载点数据", "No mount data available"},
    {"mount.stale", "陈旧", "stale"},
    {"mount.header", "挂载点使用情况", "Mount Usage"},
    {"chart.no_data", "无数据", "No data"},
    {"screen.too_small", "终端窗口过小", "Terminal too small"}
};

static i18n_lang_t g_lang = I18N_LANG_ZH;

void i18n_set_lang(i18n_lang_t lang) {
    g_lang = (lang == I18N_LANG_EN) ? I18N_LANG_EN : I18N_LANG_ZH;
}

i18n_lang_t i18n_get_lang(void) {
    return g_lang;
}

const char *i18n_get(const char *key) {
    if (!key) return "";
    for (size_t i = 0; i < sizeof(k_entries) / sizeof(k_entries[0]); i++) {
        if (strcmp(k_entries[i].key, key) == 0) {
            return (g_lang == I18N_LANG_EN) ? k_entries[i].en : k_entries[i].zh;
        }
    }
    return key;
}

int i18n_lang_from_string(const char *code, i18n_lang_t *out_lang) {
    if (!code || !out_lang) return -1;
    if (strcmp(code, "zh") == 0) {
        *out_lang = I18N_LANG_ZH;
        return 0;
    }
    if (strcmp(code, "en") == 0) {
        *out_lang = I18N_LANG_EN;
        return 0;
    }
    return -1;
}

const char *i18n_lang_code(i18n_lang_t lang) {
    return (lang == I18N_LANG_EN) ? "en" : "zh";
}
