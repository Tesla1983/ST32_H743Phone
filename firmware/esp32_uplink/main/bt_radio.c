/*
 * bt_radio.c —— ESP32 蓝牙无线电运行时开关（2026-10-10 P1）
 * 见 bt_radio.h 顶部约束说明。仅开关无线电，不涉及 SPP 收文件。
 */
#include "bt_radio.h"

#include "esp_bt.h"
#include "esp_bt_main.h"   /* esp_bluedroid_init/enable/disable/deinit */
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h" /* esp_bt_gap_set_device_name / set_scan_mode */
#include "esp_log.h"
#include <string.h>
/* uxTaskGetStackHighWaterMark：排障"是不是任务栈不够"要看栈水位。 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ⚠ 关无线电之前必须先把 SPP 服务端停掉（2026-10-10 P3 补）：
 *   SPP 的内部状态挂在 Bluedroid 上，若直接 bluedroid_deinit，下次再 init 时
 *   SPP 会带着半死不活的状态回来（实测表现为 start_srv 一直不触发 START_EVT）。
 *   反过来"bt_radio 依赖 bt_spp"是可以接受的：bt_spp_stop() 未启动时是空操作。 */
#include "bt_spp.h"

static const char *TAG = "BT_RADIO";

/* 配对 PIN（手机蓝牙配对/连接时必须输入才能连上，链路同时被加密）。
 * 用 ESP_BT_PIN_TYPE_FIXED 固定 PIN，迫使走传统 PIN 配对：手机弹出"输入密码"
 * 框，用户填 7828313；两侧 PIN 一致才生成链路密钥。改这里即可换密码。 */
#define BT_PIN_CODE "7828313"

/* 板级自检临时开关：验证完 BT 开关序列后改 0（避免每次开机都开关一遍 BT）。
 * 2026-10-10 P1 已验收通过（开/关各 RC=OK、状态码正确）⇒ 置 0。 */
#define BT_RADIO_SELFTEST 0

/*
 * 状态：
 *   0 = controller 未 init（无线电 OFF）
 *   1 = controller 已 init、无线电 OFF
 *   2 = 无线电 ON（Bluedroid 已 enable）
 * 注意：关闭走 deinit，所以 OFF 状态回落到 0，下次 enable 重新 init。
 */
/* 清旧绑定用的列表。⚠ 必须是静态数组、不能 malloc：bt_radio_enable() 跑在命令
 * 任务上下文，且专家规则禁止在任务里动态分配。绑定条数一般个位数，8 条足够。 */
#define BT_BOND_MAX 8
static esp_bd_addr_t s_bond_list[BT_BOND_MAX];

static int  s_state   = 0;
static bool s_inited  = false;

/* ---------------------------------------------------------------------------
 * GAP 回调（只做诊断 + PIN 兜底应答）
 * ---------------------------------------------------------------------------
 * ⚠ 为什么 PIN_REQ 分支基本用不上：`esp_bt_gap_set_pin(FIXED)` 时协议栈**自动**
 *   用固定 PIN 应答，IDF 文档 esp_gap_bt_api.h:965 原话 "will use fixed pin code
 *   and not callback to users" ⇒ 正常不会回调到用户。留着是给"对端要求
 *   min_16_digit"这类意外兜底。
 *   真正的价值是 AUTH_CMPL / ENC_CHG：它们是**唯一能证明"配对到底成功了没有、
 *   链路有没有加密"**的窗口 —— 手机报 socket 失败时，这两个事件能区分
 *   "根本没配对上" 和 "配对上了但 SPP 层拒了"。 */
static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        ESP_LOGI(TAG, "GAP 认证完成: stat=%d 密钥类型=%d 对端名=%s",
                 (int)param->auth_cmpl.stat,
                 (int)param->auth_cmpl.lk_type,
                 (const char *)param->auth_cmpl.device_name);
        break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
        ESP_LOGW(TAG, "GAP PIN_REQ 来了（min16=%d）⇒ 兜底回固定 PIN",
                 (int)param->pin_req.min_16_digit);
        esp_bt_pin_code_t pin = {0};
        memcpy(pin, BT_PIN_CODE, strlen(BT_PIN_CODE));
        (void)esp_bt_gap_pin_reply(param->pin_req.bda, true,
                                   (uint8_t)strlen(BT_PIN_CODE), pin);
        break;
    }

    case ESP_BT_GAP_ENC_CHG_EVT:
        ESP_LOGI(TAG, "GAP 加密模式变化: enc_mode=%d", (int)param->enc_chg.enc_mode);
        break;

    default:
        break;
    }
}

void bt_radio_init(void)
{
    s_state  = 0;
    s_inited = false;
    ESP_LOGI(TAG, "bt_radio_init: 模块就绪，无线电保持 OFF，待 bt_radio_enable()");

#if BT_RADIO_SELFTEST
    bt_radio_self_test();
#endif
}

esp_err_t bt_radio_enable(void)
{
    esp_err_t rc;

    if (!s_inited) {
        esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        rc = esp_bt_controller_init(&cfg);
        if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "controller_init 失败: %s", esp_err_to_name(rc));
            return rc;
        }
        s_inited = true;
    }

    ESP_LOGI(TAG, "enable 前 controller 状态 = %d", (int)esp_bt_controller_get_status());

    /* ⚠ 用官方宏 BTDM_CONTROLLER_MODE_EFF 而不是硬编码 ESP_BT_MODE_BTDM：
     * 本工程控制器已编为 BR/EDR 单模（CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY），
     * 运行时再请求 BTDM 会与构建模式冲突；该宏按 Kconfig 给出有效模式
     * （BR_EDR_ONLY → ESP_BT_MODE_CLASSIC_BT）。 */
    rc = esp_bt_controller_enable(BTDM_CONTROLLER_MODE_EFF);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "controller_enable 失败: %s", esp_err_to_name(rc));
        return rc;
    }

    /* ⚠ 关键：用带配置的 init 把 SSP（安全简易配对）关掉。
     * 默认 ssp_en=true ⇒ 走 SSP（Just-Works），手机**不会**问我方 PIN，
     * 固定 PIN 被无视；而且 Just-Works 链路未经认证，会被 bt_spp_start 里的
     * ESP_SPP_SEC_AUTHENTICATE 拒掉（⇒ 文件发不过来）。
     * 关掉 SSP ⇒ 强制传统 PIN 配对 ⇒ 手机弹"输入密码"框、填 7828313、
     * 链路既认证又加密，SPP 才连得上。 */
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bd_cfg.ssp_en = false;
    rc = esp_bluedroid_init_with_cfg(&bd_cfg);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "bluedroid_init 失败: %s", esp_err_to_name(rc));
        return rc;
    }
    rc = esp_bluedroid_enable();
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "bluedroid_enable 失败: %s", esp_err_to_name(rc));
        return rc;
    }

    /* GAP 回调必须在 bluedroid enable 之后注册，否则配对/加密事件一个都看不到。 */
    (void)esp_bt_gap_register_callback(bt_gap_cb);

    /* ⚠ 清掉所有旧配对绑定（2026-10-11）
     * 为什么必须清：本端配对方式已从 SSP(Just-Works) 改成传统 PIN。手机侧若还存着
     * 旧的 link key，会直接拿旧 key 来连；本端要么用不匹配的 key 认证失败、要么
     * 手机上根本不再弹"输入 PIN"框 —— 两种都表现为建不了 SPP，即手机报
     * "A Bluetooth Socket failure occurred"。
     * 清掉本端绑定后，手机拿旧 key 连会被拒，从而重新走配对并弹 PIN 框。
     * 代价：每次开蓝牙都要重输一次 7828313 —— 这正是"用密码才能连上"的要求。 */
    {
        int bn = esp_bt_gap_get_bond_device_num();
        if (bn > BT_BOND_MAX) { bn = BT_BOND_MAX; }
        if (bn > 0) {
            if (esp_bt_gap_get_bond_device_list(&bn, s_bond_list) == ESP_OK) {
                for (int i = 0; i < bn; ++i) {
                    (void)esp_bt_gap_remove_bond_device(s_bond_list[i]);
                }
                ESP_LOGI(TAG, "已清除 %d 条旧配对绑定（本次需重新输 PIN）", bn);
            }
        } else {
            ESP_LOGI(TAG, "无旧配对绑定（首次配对会要求输 PIN）");
        }
    }

    /* ⚠ 开蓝牙即立即可被手机扫描到（设设备名 + 可发现模式）。
     * 此前这步只在 bt_spp_start() 里做，导致只开抽屉蓝牙开关、没点"开始接收"
     * 时设备不可见。现在任何开蓝牙的路径都可见。 */
    (void)bt_radio_set_visible();

    /* 设固定配对 PIN：手机配对/连接时必须输入 7828313 才能连上，链路同时被加密。
     * 固定 PIN 迫使走传统 PIN 配对（而非 SSP Just-Works），从而形成真正的密码门禁。
     * 重复设幂等。注意 esp_bt_pin_code_t 是定长数组类型，不能直接对字符串字面量强转，
     * 必须拷进局部数组再传（否则报 "cast specifies array type"）。 */
    esp_bt_pin_code_t pin = {0};
    memcpy(pin, BT_PIN_CODE, strlen(BT_PIN_CODE));
    esp_err_t prc = esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED,
                                       (uint8_t)strlen(BT_PIN_CODE), pin);
    if (prc != ESP_OK) {
        ESP_LOGW(TAG, "set_pin 失败: %s（可能无法用密码保护）", esp_err_to_name(prc));
    } else {
        ESP_LOGI(TAG, "BT 已设固定 PIN（配对需输入 %s），链路将加密", BT_PIN_CODE);
    }

    s_state = 2;
    ESP_LOGI(TAG, "BT 无线电已开启（mode=0x%02X + Bluedroid）",
             (unsigned)BTDM_CONTROLLER_MODE_EFF);
    return ESP_OK;
}

esp_err_t bt_radio_disable(void)
{
    esp_err_t rc;
    if (!s_inited) {
        ESP_LOGW(TAG, "disable：未 init，无需操作");
        return ESP_OK;
    }

    /* 关闭顺序：Bluedroid 先 disable/deinit，再 controller disable/deinit。
     *
     * ⚠⚠ 每一步都单独打日志（2026-10-10 排障加的，别删）：
     *   实测「开机自检里 disable 成功，但收到 $?RADIO,BT,OFF 后**整个命令任务卡死**」
     *   —— 两者的差别是任务上下文（app_main 主任务 vs uplink_cmd 任务，栈 4096 B）
     *   和 WiFi 是否已联网。没有分步日志根本看不出卡在哪一个调用上。
     *   判据：日志停在哪一步，就是那一步卡住。 */
    ESP_LOGI(TAG, "disable 开始: 栈余量=%lu B  controller 状态=%d",
             (unsigned long)uxTaskGetStackHighWaterMark(NULL),
             (int)esp_bt_controller_get_status());

    /* 0/4：先停 SPP 服务端（空操作 = 本次没开过 SPP）。见文件顶部说明。 */
    ESP_LOGI(TAG, "disable 0/4: bt_spp_stop() ...");
    (void)bt_spp_stop();
    ESP_LOGI(TAG, "disable 0/4 done");

    ESP_LOGI(TAG, "disable 1/4: esp_bluedroid_disable() ...");
    rc = esp_bluedroid_disable();
    ESP_LOGI(TAG, "disable 1/4 done rc=%s", esp_err_to_name(rc));

    ESP_LOGI(TAG, "disable 2/4: esp_bluedroid_deinit() ...");
    rc = esp_bluedroid_deinit();
    ESP_LOGI(TAG, "disable 2/4 done rc=%s", esp_err_to_name(rc));

    ESP_LOGI(TAG, "disable 3/4: esp_bt_controller_disable() ...");
    rc = esp_bt_controller_disable();
    ESP_LOGI(TAG, "disable 3/4 done rc=%s", esp_err_to_name(rc));

    ESP_LOGI(TAG, "disable 4/4: esp_bt_controller_deinit() ...");
    rc = esp_bt_controller_deinit();
    ESP_LOGI(TAG, "disable 4/4 done rc=%s", esp_err_to_name(rc));

    ESP_LOGI(TAG, "disable 全部完成: 栈余量=%lu B",
             (unsigned long)uxTaskGetStackHighWaterMark(NULL));

    /* ⚠ 严禁 esp_bt_mem_release()：不可逆。s_inited 置 false，内存保留供再开。 */
    s_inited = false;
    s_state  = 0;
    ESP_LOGI(TAG, "BT 无线电已关闭（controller deinit，内存保留以便再开）");
    return ESP_OK;
}

bool bt_radio_is_enabled(void)
{
    return s_state == 2;
}

esp_err_t bt_radio_set_visible(void)
{
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED) {
        ESP_LOGW(TAG, "set_visible：Bluedroid 未 enable ⇒ 无法设可发现");
        return ESP_ERR_INVALID_STATE;
    }
    /* 设备名（手机蓝牙列表里的显示名）。重复设幂等。 */
    (void)esp_bt_gap_set_device_name(BT_DEV_NAME);
    /* 可连接 + 可发现：不进这个模式，手机蓝牙列表里根本看不到本机。 */
    esp_err_t rc = esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE,
                                           ESP_BT_GENERAL_DISCOVERABLE);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "set_scan_mode 失败: %s（手机可能搜不到）",
                 esp_err_to_name(rc));
    } else {
        ESP_LOGI(TAG, "BT 已可发现：设备名 \"%s\"（GENERAL_DISCOVERABLE）",
                 BT_DEV_NAME);
    }
    return rc;
}

esp_err_t bt_radio_self_test(void)
{
    ESP_LOGI(TAG, "=== 自检：开启 ===");
    esp_err_t rc = bt_radio_enable();
    ESP_LOGI(TAG, "enable rc=%s 状态=%d", esp_err_to_name(rc),
            (int)esp_bt_controller_get_status());

    ESP_LOGI(TAG, "=== 自检：关闭 ===");
    rc = bt_radio_disable();
    ESP_LOGI(TAG, "disable rc=%s 状态=%d", esp_err_to_name(rc),
            (int)esp_bt_controller_get_status());
    return rc;
}
