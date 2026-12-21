#include "i18n.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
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
    {"help.cmd.watch", "以常驻告警模式运行（需要启用告警与飞书 webhook；可由 systemd 用户服务托管）",
     "Run as a background alert daemon (alerts and Feishu webhook required; for a systemd user service)"},
    {"help.cmd.test_feishu", "向已配置的飞书 webhook 发送测试消息",
     "Send a test message to the configured Feishu webhook"},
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

    /* CLI errors */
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

    /* Alert / watch / Feishu strings (v0.3) */
    {"alert.rule.cpu", "CPU", "CPU"},
    {"alert.rule.memory", "内存", "Memory"},
    {"alert.rule.swap", "Swap", "Swap"},
    {"alert.rule.disk", "磁盘", "Disk"},
    {"alert.rule.io_busy", "IO 繁忙", "IO Busy"},
    {"alert.rule.await", "IO 等待", "IO Await"},
    {"alert.level.ok", "正常 (OK)", "OK"},
    {"alert.level.warn", "警告 (WARN)", "WARN"},
    {"alert.level.crit", "严重 (CRIT)", "CRIT"},
    {"alert.event.pending", "待定 (PENDING)", "PENDING"},
    {"alert.event.firing", "触发 (FIRING)", "FIRING"},
    {"alert.event.escalated", "升级 (ESCALATED)", "ESCALATED"},
    {"alert.event.recovered", "恢复 (RECOVERED)", "RECOVERED"},
    {"alert.msg.title", "[mtrtool 告警]", "[mtrtool ALERT]"},
    {"alert.msg.host", "主机", "Host"},
    {"alert.msg.rule", "规则", "Rule"},
    {"alert.msg.level", "级别", "Level"},
    {"alert.msg.event", "事件", "Event"},
    {"alert.msg.value", "当前值", "Value"},
    {"alert.msg.threshold", "阈值", "Threshold"},
    {"alert.msg.duration", "持续时长", "Duration"},
    {"alert.msg.duration_fmt", "%.2f 秒", "%.2f s"},
    {"alert.msg.time", "时间", "Time"},
    {"alert.msg.time_fmt", "%s (epoch=%.0f)", "%s (epoch=%.0f)"},
    {"alert.msg.note", "说明", "Note"},
    {"alert.msg.none", "无", "none"},
    {"feishu.test.title", "mtrtool 测试消息", "mtrtool test message"},
    {"feishu.test.success", "mtrtool: 飞书测试消息发送成功（主机 %s）。\n",
     "mtrtool: Feishu test message sent successfully (host %s).\n"},
    {"feishu.result.ok", "发送成功", "sent successfully"},
    {"feishu.err.webhook_missing",
     "飞书 webhook 未配置（请设置 [alerts.feishu] webhook 或环境变量 MTRTOOL_FEISHU_WEBHOOK）",
     "Feishu webhook is not configured (set [alerts.feishu] webhook or MTRTOOL_FEISHU_WEBHOOK)"},
    {"feishu.err.webhook_invalid",
     "飞书 webhook 地址无效（仅支持 http/https，且不能包含空白或控制字符）",
     "invalid Feishu webhook URL (http/https only, no whitespace or control characters)"},
    {"feishu.err.timeout_invalid", "飞书 timeout_seconds 必须为正整数",
     "Feishu timeout_seconds must be positive"},
    {"feishu.err.busy", "已有飞书发送任务在进行中",
     "a Feishu send is already in progress"},
    {"feishu.err.curl_missing", "找不到可执行的 curl：%s",
     "curl executable not found: %s"},
    {"feishu.err.launch_failed", "无法启动 curl 子进程：%s",
     "failed to launch curl child process: %s"},
    {"feishu.err.sign", "签名失败（参数或缓冲区无效）",
     "signature failed (invalid arguments or buffer too small)"},
    {"feishu.err.payload_buffer", "消息缓冲区不足", "message buffer too small"},
    {"feishu.err.curl_signal", "curl 被信号 %d 终止",
     "curl terminated by signal %d"},
    {"feishu.err.curl_exit_snippet", "curl 退出码 %d；响应：%s",
     "curl exit code %d; response: %s"},
    {"feishu.err.curl_exit", "curl 退出码 %d", "curl exit code %d"},
    {"feishu.err.response_empty", "响应为空，无法确认发送成功",
     "empty response; delivery not confirmed"},
    {"feishu.err.response_truncated",
     "响应超过捕获上限或被截断，无法确认发送成功",
     "response exceeded the capture limit or was truncated; delivery not confirmed"},
    {"feishu.err.response_nul", "响应包含 NUL 字节，无法确认发送成功",
     "response contained NUL bytes; delivery not confirmed"},
    {"feishu.err.response_not_ok", "响应未确认成功：%s",
     "response did not confirm success: %s"},
    {"feishu.err.timeout", "发送超时（%d 秒）", "send timed out after %d s"},
    {"feishu.err.redacted", "[已脱敏]", "[redacted]"},
    {"watch.err.alerts_disabled",
     "mtrtool: 告警未启用：请先设置 [alerts] enabled = true 再运行 watch。\n",
     "mtrtool: alerts are disabled; set [alerts] enabled = true before running watch.\n"},
    {"watch.err.webhook_missing",
     "mtrtool: 未配置飞书 webhook（[alerts.feishu] webhook 或 MTRTOOL_FEISHU_WEBHOOK），无法运行 watch。\n",
     "mtrtool: Feishu webhook is not configured ([alerts.feishu] webhook or MTRTOOL_FEISHU_WEBHOOK); cannot run watch.\n"},
    {"watch.err.webhook_invalid",
     "mtrtool: 飞书 webhook 地址无效（仅支持 http/https），无法运行 watch。\n",
     "mtrtool: invalid Feishu webhook URL (http/https only); cannot run watch.\n"},
    {"watch.err.timeout_invalid",
     "mtrtool: 飞书 timeout_seconds 必须为正整数，无法运行 watch。\n",
     "mtrtool: Feishu timeout_seconds must be positive; cannot run watch.\n"},
    {"watch.err.no_rules",
     "mtrtool: 所有告警规则均已禁用，无法运行 watch。\n",
     "mtrtool: all alert rules are disabled; cannot run watch.\n"},
    {"watch.err.init_failed", "mtrtool: watch 初始化失败：%s\n",
     "mtrtool: failed to initialize watch: %s\n"},
    {"watch.err.oom", "内存不足", "out of memory"},
    {"watch.started",
     "mtrtool watch 已启动：主机=%s 规则=%d（发送 SIGINT/SIGTERM 退出）\n",
     "mtrtool watch started: host=%s rules=%d (send SIGINT/SIGTERM to stop)\n"},
    {"watch.event.sent",
     "mtrtool watch: 已发送告警：规则=%s 事件=%s 级别=%s\n",
     "mtrtool watch: alert sent: rule=%s event=%s level=%s\n"},
    {"watch.event.failed",
     "mtrtool watch: 告警发送失败：规则=%s 事件=%s 级别=%s 原因：%s\n",
     "mtrtool watch: alert send failed: rule=%s event=%s level=%s reason: %s\n"},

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

const char *i18n_get_for(i18n_lang_t lang, const char *key) {
    if (!key) return "";
    for (size_t i = 0; i < sizeof(k_entries) / sizeof(k_entries[0]); i++) {
        if (strcmp(k_entries[i].key, key) == 0) {
            return (lang == I18N_LANG_EN) ? k_entries[i].en : k_entries[i].zh;
        }
    }
    return key;
}

const char *i18n_get(const char *key) {
    return i18n_get_for(g_lang, key);
}

void i18n_format_for(i18n_lang_t lang, char *out, size_t outsz,
                      const char *key, ...) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    const char *fmt = i18n_get_for(lang, key);
    va_list ap;
    va_start(ap, key);
    vsnprintf(out, outsz, fmt, ap);
    va_end(ap);
}

void i18n_format(char *out, size_t outsz, const char *key, ...) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    const char *fmt = i18n_get_for(g_lang, key);
    va_list ap;
    va_start(ap, key);
    vsnprintf(out, outsz, fmt, ap);
    va_end(ap);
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
