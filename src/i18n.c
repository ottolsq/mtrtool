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
    {"version.suffix", "（v0.1 架构与骨架）", " (v0.1 architecture + skeleton)"},
    {"help.usage", "用法：mtrtool [选项] [子命令]", "Usage: mtrtool [options] [command]"},
    {"help.commands", "子命令：", "Commands:"},
    {"help.cmd.tui", "启动终端仪表盘（默认）", "Start the terminal dashboard (default)"},
    {"help.cmd.watch", "以常驻告警模式运行（可由 systemd 用户服务托管）",
     "Run as a background alert daemon (for a systemd user service)"},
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

    /* CLI errors and skeleton stub messages */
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
    {"stub.not_implemented",
     "mtrtool: 子命令 '%s' 在 v0.1 骨架中尚未实现（计划于后续里程碑实现）。\n",
     "mtrtool: subcommand '%s' is not implemented in the v0.1 skeleton (planned for a later milestone).\n"},

    /* Basic labels (future TUI pages / tables) */
    {"common.na", "--", "--"},
    {"label.cpu", "CPU 利用率", "CPU Usage"},
    {"label.memory", "内存", "Memory"},
    {"label.swap", "Swap", "Swap"},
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
    {"page.overview", "总览", "Overview"},
    {"page.services", "服务", "Services"},
    {"page.disk", "磁盘详情", "Disk Details"},
    {"table.service", "服务", "Service"},
    {"table.tasks", "任务", "Tasks"},
    {"table.cpu", "%CPU", "%CPU"},
    {"table.memory", "内存", "Memory"},
    {"table.input", "输入/s", "Input/s"},
    {"table.output", "输出/s", "Output/s"}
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
