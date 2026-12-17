/*
 * bt_spp.c —— ESP32 经典蓝牙 SPP 服务端（P3，2026-10-10）
 * 设计说明 / API 依据 / 与旧 IDF 的差异见 bt_spp.h 顶部。
 */
#include "bt_spp.h"

#include <string.h>

#include "esp_log.h"

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_spp_api.h"

#include "bt_radio.h"     /* BT_DEV_NAME / bt_radio_set_visible */
#include "bt_file.h"      /* bt_file_push / set_peer_connected */

static const char *TAG = "bt_spp";

/* SPP 服务名（串口 App 里看到的）。设备名共用 bt_radio.h 的 BT_DEV_NAME。 */
#define SPP_SRV_NAME   "YMGUI-FILE"

static bool     s_started;
static bool     s_conn;
static uint32_t s_handle;

volatile uint32_t g_spp_opens;
volatile uint32_t g_spp_closes;
volatile uint32_t g_spp_rx;
volatile uint32_t g_spp_last_len;
volatile uint32_t g_spp_err;

/* ---------------------------------------------------------------------------
 * 事件回调（跑在 Bluedroid 的 BTC 任务上下文里）
 * ---------------------------------------------------------------------------
 * ⚠ IDF 官方头里明确建议："收到 DATA_IND 时把数据缓存起来，交给低优先级任务去
 *   处理，不要在这个回调里直接干重活"。
 *   这里直接调 bt_file_push() 是**刻意的**：它只往环形缓冲里拷字节（一次临界区），
 *   不做任何阻塞 I/O —— 比"再起一个队列 + 一个任务"少一层拷贝和一次调度。
 *   坏处是环满时这一段会丢字节（计在 g_btf_overrun 里），但环有 16 KB、主机
 *   持续拉取，正常不会满；真满了也应当在协议层看到 overrun 而不是静默丢。
 * ------------------------------------------------------------------------- */
static void spp_cb(esp_spp_cb_event_t event, esp_spp_cb_param_t *param)
{
    switch (event) {
    case ESP_SPP_INIT_EVT:
        ESP_LOGI(TAG, "SPP 初始化完成 status=%d", (int)param->init.status);
        if (param->init.status != ESP_SPP_SUCCESS) {
            g_spp_err++;
        }
        break;

    case ESP_SPP_SRV_OPEN_EVT:
        /* 手机连上来了。注意这个事件会**每次连接**都来一次（服务端可多连）。 */
        if (param->srv_open.status == ESP_SPP_SUCCESS) {
            s_handle = param->srv_open.handle;
            s_conn   = true;
            g_spp_opens++;
            bt_file_set_peer_connected(true);
            ESP_LOGI(TAG, "对端已连接（handle=%lu），可以发文件了",
                     (unsigned long)s_handle);
        } else {
            g_spp_err++;
            ESP_LOGW(TAG, "SRV_OPEN 状态异常: %d", (int)param->srv_open.status);
        }
        break;

    case ESP_SPP_DATA_IND_EVT:
        /* 文件数据本体。len 是这一包的字节数（受 SPP MTU 限制，约 990）。 */
        g_spp_last_len = param->data_ind.len;
        g_spp_rx      += param->data_ind.len;
        (void)bt_file_push(param->data_ind.data, param->data_ind.len);
        break;

    case ESP_SPP_CLOSE_EVT:
        s_conn   = false;
        s_handle = 0;
        g_spp_closes++;
        bt_file_set_peer_connected(false);
        ESP_LOGI(TAG, "对端已断开（async=%d）", (int)param->close.async);
        break;

    case ESP_SPP_CONG_EVT:
        ESP_LOGD(TAG, "拥塞状态: %d", (int)param->cong.cong);
        break;

    case ESP_SPP_START_EVT:
        ESP_LOGI(TAG, "SPP 服务端已启动 scn=%u", (unsigned)param->start.scn);
        break;

    case ESP_SPP_SRV_STOP_EVT:
        ESP_LOGI(TAG, "SPP 服务端已停止 scn=%u", (unsigned)param->srv_stop.scn);
        break;

    default:
        break;
    }
}

esp_err_t bt_spp_start(const char *name)
{
    if (s_started) {
        return ESP_OK;                       /* 幂等 */
    }
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED) {
        ESP_LOGE(TAG, "Bluedroid 未 enable ⇒ SPP 起不来（先调 bt_radio_enable）");
        return ESP_ERR_INVALID_STATE;
    }

    const char *srv = (name != NULL && name[0] != '\0') ? name : SPP_SRV_NAME;

    esp_err_t rc = esp_spp_register_callback(spp_cb);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "register_callback 失败: %s", esp_err_to_name(rc));
        return rc;
    }

    /* ⚠ 用 CB 模式（回调给数据），不是 VFS 模式。
     *   VFS 要再开一个 fd 读线程，本工程只需要"字节到手就丢进环"。 */
    esp_spp_cfg_t cfg = BT_SPP_DEFAULT_CONFIG();
    cfg.mode = ESP_SPP_MODE_CB;
    rc = esp_spp_enhanced_init(&cfg);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "enhanced_init 失败: %s", esp_err_to_name(rc));
        return rc;
    }

    /* 设备名 + 可发现模式：不做这两步，手机蓝牙列表里根本看不到本机。
     * 复用 bt_radio 的实现（与 bt_radio_enable 同一处定义，避免两处漂移）；
     * 这里再调一次是幂等兜底（确保即使单独走 SPP 路径也可见）。 */
    (void)bt_radio_set_visible();
    rc = ESP_OK;

    /* local_scn = 0 ⇒ 让协议栈自己挑一个空闲通道号。
     * 安全模式用 AUTHENTICATE：链路必须鉴权（防 MITM，传统 PIN 配对即满足），
     * 即"配对输入 7828313 且链路加密"才允许建 SPP 连接；与 bt_radio_enable 里设的
     * 固定 PIN 共同构成密码门禁。 */
    rc = esp_spp_start_srv(ESP_SPP_SEC_AUTHENTICATE, ESP_SPP_ROLE_SLAVE, 0, srv);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "start_srv 失败: %s", esp_err_to_name(rc));
        return rc;
    }

    s_started = true;
    ESP_LOGI(TAG, "SPP 服务端就绪: 设备名 \"%s\"，服务名 \"%s\"（可发现 + PIN 门禁）",
             BT_DEV_NAME, srv);
    return ESP_OK;
}

esp_err_t bt_spp_stop(void)
{
    if (!s_started) {
        return ESP_OK;
    }
    /* ⚠ 顺序：先停服务端，再 deinit。直接 deinit 会留下监听通道。
     * 两步都容错（可能已经被底层顺手关掉了）。 */
    (void)esp_spp_stop_srv();
    esp_err_t rc = esp_spp_deinit();
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "spp_deinit 失败: %s", esp_err_to_name(rc));
    }
    s_started = false;
    s_conn    = false;
    s_handle  = 0;
    bt_file_set_peer_connected(false);
    ESP_LOGI(TAG, "SPP 服务端已停止");
    return ESP_OK;
}

bool bt_spp_running(void)   { return s_started; }
bool bt_spp_connected(void) { return s_conn; }
