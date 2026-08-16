/*
#Copyright (c) 2024 Qualcomm Innovation Center, Inc. All rights reserved.
#SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include <string.h>
#include <stdint.h>

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "qcli.h"
#include "qcli_api.h"

#include "wmi.h"

#include "FreeRTOS.h"
#include "semphr.h"

#include "nt_wfm_wmi_interface.h"
#include <nt_ftm.h>

#include "wlan_dev.h"
#include "com_api.h"
#ifdef CONFIG_FWUP_DEMO
#include "ota_demo.h"
#endif
#if CONFIG_MPU_DEMO
#include "mpu_demo.h"
#endif
#ifdef CONFIG_MGMT_FILTER_DEMO
#include "mgmt_filter_demo.h"
#endif

#ifdef FERMION_SILICON
extern uint32_t UART_Send_direct(char *txbuf, uint32_t buflen);
#define UART_SEND_DIRECT(str) UART_Send_direct((str), strlen(str))
#else
#define UART_SEND_DIRECT(str)
#endif

static volatile int dead_loop = 0;

/* FTM measurement counters (defined in nt_ftm.c) — used by cmd_RTT_Start */
extern uint8_t g_rtt_index;
extern uint8_t g_ftm_number;

#ifdef NT_FN_RTT_DEMO

/* ==========================================================================
 * TCP report task — connects to Android App and exchanges JSON messages
 *
 * Usage:  rtt_tcp_start <server_ip> <port>
 *   e.g.  rtt_tcp_start 192.168.43.1 8080
 *
 * Protocol (newline-delimited text/JSON):
 *   App -> 730: rtt_scan | rtt_ap_clear | rtt_locate [ftms] [bw]
 *               rtt_ap_add <bssid> <ch> <x> <y> [assoc_flag] [ssid] [password]  (legacy text)
 *               {"cmd":"rtt_ap_add","bssid":"..","channel":N,"bw":N,"ssid":"...",
 *                "mode":"unassoc"|"assoc","security":"open"|"wpa2","password":"..."}  (JSON, new App)
 *   730 -> App: {"type":"scan_result","aps":[...]}
 *               {"type":"ftm_result","status":N,"mac":"..","distance_mm":N,...}
 * ========================================================================== */
#include "sockets.h"
#include <errno.h>
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/dhcp.h"
#include "lwip/apps/nt_dhcps.h"
#include "qapi_wlan.h"
#include "nt_common.h"

#define TCP_REPORT_TAG       "[TCP] "
#define RTT_WLAN_DEV_ID      1
#define RTT_TCP_MAX_APS      8
#define DEFAULT_AP_OFFSET_PS 23365

/* Result storage filled by _tcp_range_ap_done_cb, read by tcp_session */
static int32_t           g_tcp_ap_dist_mm  = 0;
static int               g_tcp_ap_status   = 1;
static volatile int      g_tcp_ap_expect_cb = 0;  /* set=1 before start, cleared in done_cb */
static uint8_t           g_tcp_ap_bssid[6] = {0};
static SemaphoreHandle_t g_tcp_ap_sem      = NULL;

/* TCP session globals — accessed by nt_rtt_demo_notify */
static int     g_tcp_sock             = -1;
static uint8_t g_tcp_current_bssid[6] = {0};
static char    g_tcp_current_ssid[33] = {0};

/* RTT sample arrays (defined in nt_ftm.c) */
#define RTT_MAX_LENGTH 10
extern uint32_t RTT_TOD[RTT_MAX_LENGTH];
extern uint32_t RTT_TOA[RTT_MAX_LENGTH];
extern uint32_t FAC[RTT_MAX_LENGTH];
extern uint8_t  RTT_VALID[RTT_MAX_LENGTH];

typedef struct {
    uint8_t bssid[6];
    uint8_t channel;
    char    ssid[33];
    char    password[64]; /* "open" = open network; else WPA2 passphrase */
    int      assoc;        /* 0 = unassoc FTM, 1 = connected FTM */
    uint32_t ap_offset_ps; /* per-AP cal offset, 0 = use g_ap_offset */
    uint8_t  forced_bw;    /* 0 = use App-provided bw; else force this value */
    float    x_m;
    float    y_m;
} tcp_ap_entry_t;

/* Per-AP distance calibration segment: linear fit (measured = slope*true +
 * intercept) within [range_min_mm, range_max_mm). Never extrapolates -- a
 * distance outside every segment falls back to the plain constant-offset
 * model, since a near-field slope has no basis applied to far-field. */
typedef struct {
    uint32_t range_min_mm;
    uint32_t range_max_mm;
    int32_t  intercept_mm;
    uint16_t scale_x1000;   /* slope * 1000; 1000 = no scaling */
} dist_cal_segment_t;

#define AP_CAL_SEGMENT_MAX 4

/* AP whitelist: BSSID → calibration params. Add new APs here. */
typedef struct {
    uint8_t  bssid[6];
    uint32_t ap_offset_ps;
    uint8_t  forced_bw;   /* 0 = no override */
    int      assoc;       /* 0 = unassoc FTM, 1 = connected FTM */
    char     ssid[33];
    char     password[64];
    /* Segmented scale+intercept correction, applied on top of ap_offset_ps.
     * cal_segment_cnt=0 (the default for any entry that doesn't set it
     * explicitly) means this AP behaves exactly as before -- untouched. */
    uint8_t             cal_segment_cnt;
    dist_cal_segment_t  cal_segments[AP_CAL_SEGMENT_MAX];
} ap_whitelist_entry_t;

static const ap_whitelist_entry_t g_ap_whitelist[] = {
    /* unassoc FTM, bw=9 override */
    {{0x00,0x03,0x7f,0x08,0x54,0x61}, 51267, 9, 0, "rtt-demo-HK-5g", ""},
    /* unassoc FTM, bw=9 override */
    {{0x00,0x03,0x7f,0x08,0x56,0x35}, 20500, 9, 0, "", ""},
    /* connected FTM, open auth */
    {{0x00,0x03,0x7f,0x01,0x57,0x04}, 34463, 0, 1, "rtt-demo-5g", "open"},
    /* unassoc FTM, bw=9 override */
    {{0x00,0x03,0x7f,0x07,0x90,0x13}, 30600, 9, 0, "", ""},
    /* BSSID changes on reboot; ssid is the real match path, BSSID is last-seen only */
    {{0xb2,0xaf,0xaa,0x7f,0xf1,0x9c}, 126533, 8, 0, "rtt-demo-2290", "open"},
};
#define AP_WHITELIST_CNT ((int)(sizeof(g_ap_whitelist)/sizeof(g_ap_whitelist[0])))

static const ap_whitelist_entry_t *ap_whitelist_lookup(const uint8_t *bssid)
{
    for (int i = 0; i < AP_WHITELIST_CNT; i++)
        if (memcmp(g_ap_whitelist[i].bssid, bssid, 6) == 0)
            return &g_ap_whitelist[i];
    return NULL;
}

/* Apply wl's segmented scale+intercept correction to a measured distance.
 * No matching segment (incl. wl==NULL or cal_segment_cnt==0) returns
 * dist_mm unchanged -- see dist_cal_segment_t comment for why this never
 * extrapolates a near-field-derived slope onto an uncalibrated range. */
static int32_t ap_whitelist_apply_cal(const ap_whitelist_entry_t *wl, int32_t dist_mm)
{
    if (!wl) return dist_mm;
    for (int i = 0; i < wl->cal_segment_cnt && i < AP_CAL_SEGMENT_MAX; i++) {
        const dist_cal_segment_t *seg = &wl->cal_segments[i];
        if ((uint32_t)dist_mm >= seg->range_min_mm && (uint32_t)dist_mm < seg->range_max_mm
            && seg->scale_x1000 != 0) {
            int64_t corrected = ((int64_t)dist_mm - seg->intercept_mm) * 1000 / seg->scale_x1000;
            return (int32_t)corrected;
        }
    }
    return dist_mm;
}

static const ap_whitelist_entry_t *ap_whitelist_lookup_ssid(const char *ssid)
{
    if (!ssid || !ssid[0]) return NULL;
    for (int i = 0; i < AP_WHITELIST_CNT; i++) {
        if (g_ap_whitelist[i].ssid[0] &&
            strstr(ssid, g_ap_whitelist[i].ssid) != NULL)
            return &g_ap_whitelist[i];
    }
    return NULL;
}

/* Scan cache: keep last scan results for SSID lookup (FORCE_AP mode) */
#define RTT_SCAN_CACHE_MAX 64
static qapi_WLAN_BSS_Scan_Info_t g_scan_cache[RTT_SCAN_CACHE_MAX];
static int                       g_scan_cache_cnt = 0;

static volatile int      g_tcp_stop         = 0;
static char              g_hotspot_ssid[33] = {0};
static char              g_hotspot_pass[64] = {0};
static SemaphoreHandle_t g_tcp_range_sem     = NULL;
static tcp_ap_entry_t    g_tcp_aps[RTT_TCP_MAX_APS];
static int               g_tcp_ap_cnt        = 0;
static TaskHandle_t      g_tcp_task_handle   = NULL;
static char              g_tcp_server_ip[40] = {0};
static uint16_t          g_tcp_server_port   = 0;

/* Pending result: saved when FTM completes while TCP socket is broken
 * (ch36 channel switch during unassoc FTM causes TCP on ch52 to disconnect).
 * tcp_session() delivers it on the next reconnect before waiting for new commands. */
static char g_pending_result[2048] = {0};
static int  g_pending_result_valid = 0;

static int tcp_send_line(int sock, const char *line);

/* Force-clear a stuck unassoc FTM session before starting the next AP.
 * clear_aps() returning nonzero means the previous AP's session is still
 * MEASURING (shouldn't normally happen given the wait budgets used at each
 * call site, but guard anyway): stop it explicitly so it can't mutate
 * g_unassoc_ctx.aps[] via a stale index later, then give the HAL the same
 * ~500ms settle window the normal per-AP path gets so the next AP's first
 * attempt isn't starved. */
static void unassoc_ftm_force_clear_aps(void)
{
    if (nt_unassoc_ftm_clear_aps() != 0) {
        nt_unassoc_ftm_stop();
        nt_unassoc_ftm_clear_aps();
        qurt_thread_sleep(500);
    }
}

static int32_t rtt_calc_std_dev_mm(void)
{
    int n = (int)g_rtt_index;
    if (n < 2) return 0;

    int64_t samples[RTT_MAX_LENGTH];
    int cnt = 0;
    int64_t sum = 0;
    for (int i = 0; i < n && i < RTT_MAX_LENGTH; i++) {
        if (!(RTT_VALID[i] & 0x03)) continue;
        int64_t rtt = nt_rtt_calculation(0, RTT_TOA[i], RTT_TOD[i], 0, FAC[i]);
        int64_t dist_cm = nt_distance_cal(rtt);
        if (dist_cm <= -100000 || dist_cm >= 100000) continue;
        samples[cnt] = dist_cm * 10;
        sum += samples[cnt];
        cnt++;
    }
    if (cnt < 2) return 0;

    int64_t mean = sum / cnt;
    int64_t var = 0;
    for (int i = 0; i < cnt; i++) {
        int64_t d = samples[i] - mean;
        var += d * d;
    }
    var /= cnt;

    if (var <= 0) return 0;
    int64_t x = var;
    int64_t y = (x + 1) / 2;
    while (y < x) { x = y; y = (x + var / x) / 2; }
    return (int32_t)x;
}
#endif /* NT_FN_RTT_DEMO */

/*
 * RTT/FTM QCLI demo
 */
extern qurt_pipe_t msg_wfm_wmi_id;

typedef struct {
    uint64_t t1;
    uint64_t t2;
    uint64_t t3;
    uint64_t t4;
    uint16_t fac;
    uint32_t base_delay;    /* from PHY/BDF (phyRTT_enable) */
    int32_t  rtt;           /* corrected RTT (time unit follows nt_rtt_calculation) */
    int32_t  tof;           /* rtt/2 */
    uint32_t distance_mm;   /* derived (approx) */
    uint8_t  valid;
    uint8_t  seq;
} rtt_sample_t;

static SemaphoreHandle_t g_rtt_sync_sem = NULL;
static int64_t g_last_rtt_distance_mm = 0;
static int g_rtt_status = -1; /* 0 = Success, -1 = Fail */
QCLI_Group_Handle_t qcli_rtt_group;

#ifdef NT_FN_FTM
/* Demo-side config cache (default) */
static usr_ftm g_cfg = {
    .ftm_mode = FTM_INITIATOR,
    .location = 0,
    .location_type = 0,
    .asap = 1,
    .ftms_per_burst = 8,
    .no_of_bur_exp = 0,
    .min_delta_ftm = 20,
    .burst_duration = 15,
    .burst_period = 0,
    .cal_val = 0,
    .format_and_bw = 0,
};
#endif // NT_FN_FTM
#ifdef NT_FN_RTT_DEMO
extern uint32_t g_ap_offset;
extern qapi_Status_t wmi_disconnect(void);
static int g_offset_user_set = 0; /* 1 = user explicitly set via set_base_delay, whitelist skipped */

static void rtt_demo_print_connected_bssid(void)
{
#ifdef NT_DEV_STA_ID
    extern dev_common_t *gpDevCommon;
    if (gpDevCommon && gpDevCommon->devp[NT_DEV_STA_ID] && gpDevCommon->devp[NT_DEV_STA_ID]->bss) {
        devh_t *dev = gpDevCommon->devp[NT_DEV_STA_ID];
        uint8_t *bssid = dev->bss->ni_bssid;
        printf("RTT: Connected BSSID=%02x:%02x:%02x:%02x:%02x:%02x\n",
               bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
        const ap_whitelist_entry_t *wl = ap_whitelist_lookup(bssid);
        if (wl && !g_offset_user_set) {
            g_ap_offset = wl->ap_offset_ps;
            if (wl->forced_bw) g_cfg.format_and_bw = wl->forced_bw;
            printf("rtt_start: whitelist hit offset=%u bw=%u\r\n", g_ap_offset, g_cfg.format_and_bw);
        } else {
            printf("rtt_start: no whitelist entry, using offset=%u\r\n", g_ap_offset);
        }
        return;
    }
#endif
    printf("RTT: Connected BSSID=unknown");
}

#else
extern uint32_t g_dynamic_base_delay;
#endif
void nt_rtt_demo_notify(int64_t dist_cm)
{
    if (dist_cm > 100000 || dist_cm < -100000)
        g_last_rtt_distance_mm = -1;
    else
        g_last_rtt_distance_mm = dist_cm * 10;

#ifdef NT_FN_RTT_DEMO
    if (g_last_rtt_distance_mm != -1) {
        const ap_whitelist_entry_t *wl = ap_whitelist_lookup(g_tcp_current_bssid);
        g_last_rtt_distance_mm = ap_whitelist_apply_cal(wl, (int32_t)g_last_rtt_distance_mm);
    }
#endif

    g_rtt_status = 0;

#ifdef NT_FN_RTT_DEMO
    /* Send result via TCP only when connected and NOT in unassoc FTM mode */
    if (g_tcp_sock >= 0 && g_tcp_ap_sem == NULL) {
        char line[256];
        int32_t dist_send = (int32_t)g_last_rtt_distance_mm;
        int status       = (g_last_rtt_distance_mm == -1) ? 1 : 0;
        int32_t std_dev  = rtt_calc_std_dev_mm();
        uint32_t ts_ms   = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

        snprintf(line, sizeof(line),
                 "{\"type\":\"ftm_result\","
                 "\"status\":%d,"
                 "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                 "\"ssid\":\"%s\","
                 "\"distance_mm\":%d,"
                 "\"distance_std_dev_mm\":%d,"
                 "\"rssi\":0,"
                 "\"num_attempted_measurements\":%d,"
                 "\"num_successful_measurements\":%d,"
                 "\"ranging_timestamp_ms\":%u}",
                 status,
                 g_tcp_current_bssid[0], g_tcp_current_bssid[1], g_tcp_current_bssid[2],
                 g_tcp_current_bssid[3], g_tcp_current_bssid[4], g_tcp_current_bssid[5],
                 g_tcp_current_ssid,
                 dist_send,
                 std_dev,
                 (int)g_ftm_number,
                 (int)g_rtt_index,
                 ts_ms);
        tcp_send_line(g_tcp_sock, line);
        printf(TCP_REPORT_TAG "notify sent: %s\r\n", line);
    }
#endif /* NT_FN_RTT_DEMO */

    if (g_rtt_sync_sem != NULL)
        xSemaphoreGive(g_rtt_sync_sem);
    else
        printf("RTT Async: %d mm\r\n", (int)g_last_rtt_distance_mm);
}


static int util_parse_mac(const char *mac_str, uint8_t *mac_out)
{
    int values[6];
    if (sscanf(mac_str, "%x:%x:%x:%x:%x:%x",
               &values[0], &values[1], &values[2],
               &values[3], &values[4], &values[5]) == 6)
    {
        for (int i = 0; i < 6; ++i)
            mac_out[i] = (uint8_t)values[i];
        return 0;
    }
    return -1;
}

static int wmi_send_cmd(uint16_t cmd_id, void *data, uint16_t len)
{
    wmi_msg_struct_t msg;
    memset(&msg, 0x0, sizeof(msg));
    msg.msg_struct.return_status = eWiFiNotSupported;
    msg.trans_wmi_message_id = cmd_id;
    msg.msg_struct.vo_data = data;
    msg.msg_struct.vo_data_len = len;

    if (QURT_EOK != qurt_pipe_send_timed(msg_wfm_wmi_id, &msg, pdMS_TO_TICKS(100)))
    {
        printf("Error: Failed to send WMI command 0x%x", cmd_id);
        return -1;
    }
    return 0;
}

#ifdef NT_FN_FTM
static QCLI_Command_Status_t cmd_RTT_Cfg(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List)
{
    /* Example: rtt_cfg ftms=8 delta=20 asap=1 bw=0 cal=0x0 */
    for (uint32_t i = 0; i < Parameter_Count; i++) {
        const char *s = Parameter_List[i].String_Value;
        if (s == NULL || s[0] == 0) {
            continue;
        }

        if (strncmp(s, "ftms=", 5) == 0) g_cfg.ftms_per_burst = (uint8_t)atoi(s + 5);
        else if (strncmp(s, "delta=", 6) == 0) g_cfg.min_delta_ftm = (uint8_t)atoi(s + 6);
        else if (strncmp(s, "asap=", 5) == 0) g_cfg.asap = (uint8_t)atoi(s + 5);
        else if (strncmp(s, "bw=", 3) == 0) g_cfg.format_and_bw = (uint8_t)atoi(s + 3);
        else if (strncmp(s, "cal=", 4) == 0) g_cfg.cal_val = (uint32_t)strtoul(s + 4, NULL, 0);
        else if (strncmp(s, "dur=", 4) == 0) g_cfg.burst_duration = (uint8_t)atoi(s + 4);
        else if (strncmp(s, "period=", 7) == 0) g_cfg.burst_period = (uint16_t)atoi(s + 7);
    }

    printf("RTT CFG: ftms=%d delta=%d asap=%d bw=%d dur=%d period=%d cal=0x%x",
           g_cfg.ftms_per_burst, g_cfg.min_delta_ftm, g_cfg.asap, g_cfg.format_and_bw,
           g_cfg.burst_duration, g_cfg.burst_period, g_cfg.cal_val);
    return QCLI_STATUS_SUCCESS_E;
}
static QCLI_Command_Status_t cmd_RTT_Start(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List)
{
    uint32_t burst_cnt = g_cfg.ftms_per_burst;
    g_ftm_number = g_cfg.ftms_per_burst;
    g_rtt_index = 0;

    if (Parameter_Count > 1 && Parameter_List[1].Integer_Is_Valid) {
        burst_cnt = (uint32_t)Parameter_List[1].Integer_Value;
    }

#ifdef NT_FN_RTT_DEMO
    rtt_demo_print_connected_bssid();
#endif

    if (g_rtt_sync_sem == NULL) {
        g_rtt_sync_sem = xSemaphoreCreateBinary();
    }

    xSemaphoreTake(g_rtt_sync_sem, 0);
    g_rtt_status = -1;

    usr_ftm ftm_config = g_cfg;
    ftm_config.ftm_mode = FTM_INITIATOR;
    ftm_config.ftms_per_burst = (uint8_t)burst_cnt;

    if (wmi_send_cmd(WMI_SET_RTT_CFG, &ftm_config, sizeof(ftm_config)) != 0) {
        return QCLI_STATUS_ERROR_E;
    }

    if (wmi_send_cmd(WMI_SEND_FTM_FRAME, NULL, 0) != 0) {
        return QCLI_STATUS_ERROR_E;
    }

    printf("g_rtt_index=%d, g_ftm_number=%d\r\n", g_rtt_index, g_ftm_number);
    return QCLI_STATUS_SUCCESS_E;
}

static QCLI_Command_Status_t cmd_RTT_Status(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List)
{
    (void)Parameter_Count;
    (void)Parameter_List;

    printf("RTT STATUS: last=%lld mm, status=%d ",
           (long long)g_last_rtt_distance_mm, g_rtt_status);
    printf("RTT CFG: ftms=%d delta=%d asap=%d bw=%d dur=%d period=%d cal=0x%x",
           g_cfg.ftms_per_burst, g_cfg.min_delta_ftm, g_cfg.asap, g_cfg.format_and_bw,
           g_cfg.burst_duration, g_cfg.burst_period, g_cfg.cal_val);

    return QCLI_STATUS_SUCCESS_E;
}
#endif // NT_FN_FTM

#ifdef NT_FN_FTM
QCLI_Command_Status_t cmd_set_rtt_base_delay(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List) {
    if (Parameter_Count < 1) {
        printf("Usage: set_base_delay <ps|cal|clr>\n"
               "  cal  - offset=0, skip whitelist (calibration mode)\n"
               "  clr  - restore whitelist priority\n"
               "  <ps> - set offset in ps, skip whitelist\n"
               "Note: rtt_locate always restores whitelist automatically.\n");
        return QCLI_STATUS_SUCCESS_E;
    }
#ifdef NT_FN_RTT_DEMO
    const char *arg = (const char *)Parameter_List[0].String_Value;
    if (strcmp(arg, "cal") == 0) {
        g_ap_offset = 0;
        g_offset_user_set = 1;
        printf("RTT: calibration mode, offset=0, whitelist skipped\n");
    } else if (strcmp(arg, "clr") == 0) {
        g_offset_user_set = 0;
        printf("RTT: whitelist priority restored\n");
    } else {
        g_ap_offset = (uint32_t)atoi(arg);
        g_offset_user_set = 1;
        printf("RTT: offset=%u ps, whitelist skipped\n", g_ap_offset);
    }
#else
    g_dynamic_base_delay = (uint32_t)atoi((char*)Parameter_List[0].String_Value);
    printf("RTT: ap_offset updated to %d ps\n", g_dynamic_base_delay);
#endif
    return QCLI_STATUS_SUCCESS_E;
}

/**
 * set_fac_th <1|2> [value|default]
 * Get/set RACTL_CHE_RTT2_FAC_TH_FACT_1/2 hardware multipath threshold (0-63).
 * Debug/tuning knob only, session-only (resets to HW default on reboot/reflash).
 */
QCLI_Command_Status_t cmd_set_fac_th(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List) {
    if (Parameter_Count < 1) {
        printf("Usage: set_fac_th <1|2> [value|default]\n"
               "  no value  - print current TH1/TH2\n"
               "  <0-63>    - set threshold value\n"
               "  default   - restore HW default (TH1=0x13, TH2=0x20)\n");
        return QCLI_STATUS_SUCCESS_E;
    }
    uint8_t which = (uint8_t)atoi((char *)Parameter_List[0].String_Value);
    if (which != 1 && which != 2) {
        printf("set_fac_th: which must be 1 or 2\n");
        return QCLI_STATUS_ERROR_E;
    }
    if (Parameter_Count < 2) {
        printf("FAC_TH_FACT_%u = %u\n", which, nt_ftm_get_fac_th(which));
        return QCLI_STATUS_SUCCESS_E;
    }
    const char *arg = (const char *)Parameter_List[1].String_Value;
    uint8_t old_val = nt_ftm_get_fac_th(which);
    uint8_t new_val = (strcmp(arg, "default") == 0) ? ((which == 2) ? 0x20 : 0x13)
                                                      : (uint8_t)(atoi(arg) & 0x3F);
    nt_ftm_set_fac_th(which, new_val);
    printf("FAC_TH_FACT_%u: %u -> %u\n", which, old_val, nt_ftm_get_fac_th(which));
    return QCLI_STATUS_SUCCESS_E;
}

/**
 * set_fac_ctrl [ep=0|1] [amp=0|1] [default]
 * Get/set RACTL_CHE_RTT2_FAC_CTRL bits: FAC_EARLY_PEAK(bit0), FAC_AMP_CORRECT(bit1).
 * Debug/tuning knob only, session-only (resets to HW default 0x3 on reboot/reflash).
 */
QCLI_Command_Status_t cmd_set_fac_ctrl(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List) {
    uint8_t old_val = nt_ftm_get_fac_ctrl();
    if (Parameter_Count < 1) {
        printf("Usage: set_fac_ctrl [ep=0|1] [amp=0|1] [default]\n"
               "  no arg    - print current FAC_CTRL (EARLY_PEAK/AMP_CORRECT)\n"
               "  ep=0|1    - set FAC_EARLY_PEAK bit\n"
               "  amp=0|1   - set FAC_AMP_CORRECT bit\n"
               "  default   - restore HW default (EARLY_PEAK=1, AMP_CORRECT=1)\n");
        printf("FAC_CTRL: EARLY_PEAK=%u AMP_CORRECT=%u\n",
               old_val & 0x1, (old_val & 0x2) ? 1 : 0);
        return QCLI_STATUS_SUCCESS_E;
    }
    if (strcmp((char *)Parameter_List[0].String_Value, "default") == 0) {
        nt_ftm_set_fac_ctrl(0x3);
        old_val = nt_ftm_get_fac_ctrl();
        printf("FAC_CTRL: restored to default EARLY_PEAK=%u AMP_CORRECT=%u\n",
               old_val & 0x1, (old_val & 0x2) ? 1 : 0);
        return QCLI_STATUS_SUCCESS_E;
    }
    uint8_t new_val = old_val;
    for (uint32_t i = 0; i < Parameter_Count; i++) {
        const char *arg = (const char *)Parameter_List[i].String_Value;
        if (strncmp(arg, "ep=", 3) == 0) {
            if (atoi(arg + 3) != 0) {
                new_val |= 0x1;
            } else {
                new_val &= ~0x1;
            }
        } else if (strncmp(arg, "amp=", 4) == 0) {
            if (atoi(arg + 4) != 0) {
                new_val |= 0x2;
            } else {
                new_val &= ~0x2;
            }
        } else {
            printf("set_fac_ctrl: unknown arg '%s'\n", arg);
            return QCLI_STATUS_ERROR_E;
        }
    }
    nt_ftm_set_fac_ctrl(new_val);
    old_val = nt_ftm_get_fac_ctrl();
    printf("FAC_CTRL: EARLY_PEAK=%u AMP_CORRECT=%u\n",
           old_val & 0x1, (old_val & 0x2) ? 1 : 0);
    return QCLI_STATUS_SUCCESS_E;
}
#endif // NT_FN_FTM

#ifdef NT_FN_RTT_DEMO
/*
 * Unassociated multi-AP FTM commands
 * Usage:
 *   rtt_ap_add  <bssid> <channel> <x_m> <y_m>
 *   rtt_ap_clear
 *   rtt_range  <bssid> <channel> <x_m> <y_m> //for single AP test
 *   rtt_locate  [ftms_per_burst] [format_bw]
 */
static void _locate_done_cb(const unassoc_ftm_position_t *pos, void *ctx)
{
    (void)ctx;
    if (pos && pos->valid) {
        int xi = (int)pos->x_m;
        int xd = (int)((pos->x_m - (float)xi) * 100.0f);
        if (xd < 0) xd = -xd;
        int yi = (int)pos->y_m;
        int yd = (int)((pos->y_m - (float)yi) * 100.0f);
        if (yd < 0) yd = -yd;
        int ei = (int)pos->error_m;
        int ed = (int)((pos->error_m - (float)ei) * 100.0f);
        if (ed < 0) ed = -ed;
        printf("\r\n[LOCATE] Position: X=%d.%02d m  Y=%d.%02d m  err=%d.%02d m\r\n",
               xi, xd, yi, yd, ei, ed);
    } else {
        printf("\r\n[LOCATE] Positioning failed (not enough valid measurements)\r\n");
    }
}

/**
 * rtt_ap_add <bssid_hex> <channel> <x_m> <y_m>
 * Example: rtt_ap_add AA:BB:CC:DD:EE:FF 6 0.0 5.0
 */
static QCLI_Command_Status_t cmd_rtt_ap_add(uint32_t Parameter_Count,
                                             QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 4) {
        printf("Usage: rtt_ap_add <bssid> <channel> <x_m> <y_m>\r\n");
        return QCLI_STATUS_USAGE_E;
    }

    /* Parse BSSID: accept "AA:BB:CC:DD:EE:FF" format */
    uint8_t bssid[6];
    const char *s = (const char *)Parameter_List[0].String_Value;
    unsigned int v[6] = {0, 0, 0, 0, 0, 0};
    int parsed = 0;

    if (strlen(s) == 17) {
        parsed = sscanf(s, "%x:%x:%x:%x:%x:%x",
                        &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    } else if (strlen(s) == 12) {
        /* AABBCCDDEEFF format: parse each byte manually */
        parsed = 0;
        for (int i = 0; i < 6; i++) {
            unsigned int byte_val = 0;
            if (sscanf(s + i * 2, "%2x", &byte_val) == 1) {
                v[i] = byte_val;
                parsed++;
            }
        }
    }

    if (parsed != 6) {
        printf("rtt_ap_add: invalid BSSID format (expected AA:BB:CC:DD:EE:FF)\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    for (int i = 0; i < 6; i++) {
        bssid[i] = (uint8_t)(v[i] & 0xFF);
    }

    uint8_t channel = (uint8_t)atoi((char *)Parameter_List[1].String_Value);
    float   x_m     = (float)atof((char *)Parameter_List[2].String_Value);
    float   y_m     = (float)atof((char *)Parameter_List[3].String_Value);

    if (nt_unassoc_ftm_add_ap(bssid, channel, x_m, y_m) != 0) {
        printf("rtt_ap_add: AP table full\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    int x_int = (int)x_m;
    int x_dec = (int)((x_m - (float)x_int) * 10.0f);
    if (x_dec < 0) x_dec = -x_dec;
    int y_int = (int)y_m;
    int y_dec = (int)((y_m - (float)y_int) * 10.0f);
    if (y_dec < 0) y_dec = -y_dec;
    printf("rtt_ap_add: AP added (ch=%u x=%d.%d y=%d.%d)\r\n",
           channel, x_int, x_dec, y_int, y_dec);
    return QCLI_STATUS_SUCCESS_E;
}

/**
 * rtt_ap_clear
 * Remove all registered anchor APs.
 */
static QCLI_Command_Status_t cmd_rtt_ap_clear(uint32_t Parameter_Count,
                                               QCLI_Parameter_t *Parameter_List)
{
    (void)Parameter_Count;
    (void)Parameter_List;
    nt_unassoc_ftm_clear_aps();
    printf("rtt_ap_clear: AP list cleared\r\n");
    return QCLI_STATUS_SUCCESS_E;
}

/**
 * rtt_range <bssid> <channel> [ftms] [bw]
 * Single-AP unassociated FTM ranging (no trilateration needed).
 * Useful for debugging: tests whether the AP responds to FTM at all.
 * Result is printed via the locate done callback (valid=0 on timeout).
 */
static void _range_done_cb(const unassoc_ftm_position_t *pos, void *ctx)
{
    (void)pos;
    (void)ctx;
    const unassoc_ftm_ap_entry_t *ap = nt_unassoc_ftm_get_ap(0);
    if (ap && ap->measured) {
        const ap_whitelist_entry_t *wl = ap_whitelist_lookup(ap->bssid);
        int32_t dist_mm  = (int32_t)(int64_t)ap->distance_mm;
        dist_mm = ap_whitelist_apply_cal(wl, dist_mm);
        int32_t dist_cm  = dist_mm / 10;
        int32_t dist_int = dist_cm / 100;
        int32_t dist_dec = abs(dist_cm % 100);
        printf("\r\n[RANGE] Distance: %d.%02d m  (%d mm)\r\n",
               dist_int, dist_dec, dist_mm);
        /* Same BSSID-keyed K*MAD round history the SAP demo path reads;
         * repeated rtt_range calls against the same BSSID accumulate into
         * the same window (clear_aps() does not reset it), so this becomes
         * meaningful after a few consecutive calls. */
        const unassoc_ftm_bssid_history_t *hist = nt_unassoc_ftm_get_history(ap->bssid);
        if (hist) {
            int32_t smoothed_mm = ap_whitelist_apply_cal(wl, (int32_t)hist->smoothed_distance_mm);
            printf("[RANGE] Round filter: smoothed_mm=%d low_conf=%d (window=%u samples)\r\n",
                   smoothed_mm, hist->low_confidence, hist->history_count);
        }
    } else {
        printf("\r\n[RANGE] Measurement failed (AP did not respond or timed out)\r\n");
        printf("[RANGE] Possible causes:\r\n");
        printf("  1. AP does not support FTM (check AP firmware/config)\r\n");
        printf("  2. AP requires association before FTM (not all APs support unassoc FTM)\r\n");
        printf("  3. Wrong channel number (check with rtt_ap_add ch=<N>)\r\n");
        printf("  4. AP MAC address mismatch\r\n");
    }
}

static QCLI_Command_Status_t cmd_rtt_range(uint32_t Parameter_Count,
                                            QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 2) {
        printf("Usage: rtt_range <bssid> <channel> [ftms=3] [bw=4]\r\n");
        printf("  bssid:   AP MAC, e.g. 3e:a1:27:10:10:81\r\n");
        printf("  channel: 802.11 channel, e.g. 48 (5GHz) or 6 (2.4GHz)\r\n");
        printf("  ftms:    FTM frames per burst (default 3)\r\n");
        printf("  bw:      format_and_bw code (default 4 = HT20)\r\n");
        return QCLI_STATUS_USAGE_E;
    }

#ifdef NT_DEV_STA_ID
    extern dev_common_t *gpDevCommon;
    if (!gpDevCommon || !gpDevCommon->devp[NT_DEV_STA_ID]) {
        printf("rtt_range: device not available\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    devh_t *dev = gpDevCommon->devp[NT_DEV_STA_ID];
#else
    extern devh_t *gdevp;
    devh_t *dev = gdevp;
#endif

    uint8_t bssid[6];
    const char *s = (const char *)Parameter_List[0].String_Value;
    unsigned int v[6] = {0};
    int parsed = 0;
    if (strlen(s) == 17) {
        parsed = sscanf(s, "%x:%x:%x:%x:%x:%x",
                        &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    } else if (strlen(s) == 12) {
        parsed = 0;
        for (int i = 0; i < 6; i++) {
            unsigned int bv = 0;
            if (sscanf(s + i * 2, "%2x", &bv) == 1) { v[i] = bv; parsed++; }
        }
    }
    if (parsed != 6) {
        printf("rtt_range: invalid BSSID format\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    for (int i = 0; i < 6; i++) bssid[i] = (uint8_t)(v[i] & 0xFF);

    uint8_t channel = (uint8_t)atoi((char *)Parameter_List[1].String_Value);
    uint8_t ftms    = (Parameter_Count >= 3)
                      ? (uint8_t)atoi((char *)Parameter_List[2].String_Value) : 3;
    uint8_t bw      = (Parameter_Count >= 4)
                      ? (uint8_t)atoi((char *)Parameter_List[3].String_Value) : 4;

    /* Auto-apply whitelist: override ap_offset + bw if not explicitly provided */
    const ap_whitelist_entry_t *wl = ap_whitelist_lookup(bssid);
    if (wl && !g_offset_user_set) {
        if (wl->ap_offset_ps) g_ap_offset = wl->ap_offset_ps;
        if (wl->forced_bw && Parameter_Count < 4) bw = wl->forced_bw;
        printf("rtt_range: whitelist hit offset=%u bw=%u\r\n", g_ap_offset, bw);
    }

    nt_unassoc_ftm_clear_aps();
    if (nt_unassoc_ftm_add_ap(bssid, channel, 0.0f, 0.0f) != 0) {
        printf("rtt_range: failed to add AP\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    printf("rtt_range: starting unassoc FTM to %02x:%02x:%02x:%02x:%02x:%02x ch=%u ftms=%u bw=%u\r\n",
           bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5],
           channel, ftms, bw);

    int rc = nt_unassoc_ftm_start(dev, ftms, bw, _range_done_cb, NULL);
    if (rc != 0) {
        printf("rtt_range: failed to start (rc=%d)\r\n", rc);
        return QCLI_STATUS_ERROR_E;
    }
    printf("rtt_range: waiting for result (timeout=%d ms)...\r\n",
           UNASSOC_FTM_SESSION_TIMEOUT_MS);
    return QCLI_STATUS_SUCCESS_E;
}

/**
 * rtt_locate [ftms_per_burst] [format_bw]
 * Start sequential unassociated FTM ranging and compute 2-D position.
 */
static QCLI_Command_Status_t cmd_rtt_locate(uint32_t Parameter_Count,
                                             QCLI_Parameter_t *Parameter_List)
{
#ifdef NT_DEV_STA_ID
    extern dev_common_t *gpDevCommon;
    if (!gpDevCommon || !gpDevCommon->devp[NT_DEV_STA_ID]) {
        printf("rtt_locate: device not available\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    devh_t *dev = gpDevCommon->devp[NT_DEV_STA_ID];
#else
    extern devh_t *gdevp;
    devh_t *dev = gdevp;
#endif

    uint8_t ftms = (Parameter_Count >= 1)
                   ? (uint8_t)atoi((char *)Parameter_List[0].String_Value) : 3;
    uint8_t bw   = (Parameter_Count >= 2)
                   ? (uint8_t)atoi((char *)Parameter_List[1].String_Value) : 4;

    /* Restore whitelist priority on every locate run */
    if (g_offset_user_set) {
        g_offset_user_set = 0;
        printf("rtt_locate: whitelist priority restored\r\n");
    }

    int rc = nt_unassoc_ftm_start(dev, ftms, bw, _locate_done_cb, NULL);
    if (rc != 0) {
        printf("rtt_locate: failed to start (rc=%d)\r\n", rc);
        return QCLI_STATUS_ERROR_E;
    }
    printf("rtt_locate: ranging started (ftms=%u bw=%u)\r\n", ftms, bw);
    return QCLI_STATUS_SUCCESS_E;
}


QCLI_Command_Status_t cmd_set_phy_delay(uint32_t Parameter_Count, QCLI_Parameter_t *Parameter_List) {
    if (Parameter_Count < 1) {
        printf("RTT: offset=%u ps (default=%u)\n", g_ap_offset, DEFAULT_AP_OFFSET_PS);
        return QCLI_STATUS_SUCCESS_E;
    }
    uint32_t val = (uint32_t)atoi((char*)Parameter_List[0].String_Value);
    g_ap_offset = (val == 0) ? DEFAULT_AP_OFFSET_PS : val;
    printf("RTT: offset updated to %u ps%s\n", g_ap_offset, (val == 0) ? " (default)" : "");
    return QCLI_STATUS_SUCCESS_E;
}

/* SO_SNDTIMEO is not a hard deadline on this lwIP -- with a peer that never
 * ACKs, send() can still block indefinitely. select()-for-writability uses a
 * real countdown instead (same pattern as mqtt_platform/plaintext_posix.c). */
#define TCP_SEND_LINE_TIMEOUT_SEC 3

/* Send one null-terminated line over TCP (append '\n'). Returns 0 on success,
 * -1 if the socket never became writable / send failed (caller should treat
 * the link as dead rather than retrying further sends on it). */
static int tcp_send_line(int sock, const char *line)
{
    int len = strlen(line);
    char *buf = malloc(len + 2);
    if (!buf) return -1;
    memscpy(buf, len + 2, line, len);
    buf[len]     = '\n';
    buf[len + 1] = '\0';

    int to_send = len + 1;
    int sent_total = 0;
    int ret = 0;
    while (sent_total < to_send) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(sock, &wset);
        struct timeval tv = {.tv_sec = TCP_SEND_LINE_TIMEOUT_SEC, .tv_usec = 0};
        int sel = select(sock + 1, NULL, &wset, NULL, &tv);
        if (sel <= 0) {
            printf(TCP_REPORT_TAG "tcp_send_line: select() %s, aborting send\r\n",
                   sel == 0 ? "timed out" : "failed");
            ret = -1;
            break;
        }
        int n = send(sock, buf + sent_total, to_send - sent_total, 0);
        if (n <= 0) {
            printf(TCP_REPORT_TAG "tcp_send_line: send() failed (n=%d)\r\n", n);
            ret = -1;
            break;
        }
        sent_total += n;
    }
    free(buf);
    return ret;
}

static void _tcp_range_ap_done_cb(const unassoc_ftm_position_t *pos, void *ctx)
{
    (void)pos; (void)ctx;
    if (!g_tcp_ap_expect_cb) {
        printf(TCP_REPORT_TAG "done_cb: stale callback ignored\r\n");
        return;
    }
    g_tcp_ap_expect_cb = 0;
    printf(TCP_REPORT_TAG "done_cb called\r\n");
    const unassoc_ftm_ap_entry_t *ap = nt_unassoc_ftm_get_ap(0);
    if (ap) {
        printf(TCP_REPORT_TAG "done_cb: ap found measured=%d raw_dist_mm=%d\r\n",
               (int)ap->measured, (int32_t)(int64_t)ap->distance_mm);
        int32_t d = (int32_t)(int64_t)ap->distance_mm;
        d = ap_whitelist_apply_cal(ap_whitelist_lookup(ap->bssid), d);
        g_tcp_ap_status  = ap->measured ? 0 : 1;
        g_tcp_ap_dist_mm = ap->measured ? d : -1;
        memscpy(g_tcp_ap_bssid, 6, ap->bssid, 6);
    } else {
        printf(TCP_REPORT_TAG "done_cb: ap entry NULL\r\n");
    }
    printf(TCP_REPORT_TAG "done_cb: result dist=%d mm status=%d\r\n",
           g_tcp_ap_dist_mm, g_tcp_ap_status);
    if (g_tcp_ap_sem)
        xSemaphoreGive(g_tcp_ap_sem);
}

/* ==========================================================================
 * rtt_bench <mode> <ap_idx_list> <rounds> [ftms] [bw]
 *   mode: 0=stay disconnected, 1=stay connected (no disconnect/reconnect),
 *         2=disconnect+reconnect every round (mirrors TCP demo behavior)
 *   ap_idx_list: comma-separated indices into g_ap_whitelist[], e.g. "0,3"
 *   rounds: 1..RTT_BENCH_MAX_ROUNDS
 * Runs N rounds device-side and prints per-AP mean/median/std at the end.
 * ========================================================================== */
#define RTT_BENCH_MAX_ROUNDS 100
#define RTT_BENCH_MAX_APS    UNASSOC_FTM_MAX_APS
#define RTT_BENCH_CHANNEL    36  /* all current whitelist APs operate on ch36 */

static void rtt_bench_disconnect(devh_t *dev)
{
    if (!CM_DEVICE_CONNECTED(dev)) return;
    printf("rtt_bench: disconnecting from hotspot\r\n");
    wmi_disconnect();
    for (int w = 0; w < 50; w++) {
        if (!CM_DEVICE_CONNECTED(dev)) break;
        qurt_thread_sleep(10);
    }
}

static void rtt_bench_reconnect(devh_t *dev, const char *ssid, const char *pass)
{
    if (!ssid[0]) {
        printf("rtt_bench: no saved SSID, cannot reconnect\r\n");
        return;
    }
    printf("rtt_bench: reconnecting to ssid=%s\r\n", ssid);
    if (pass[0]) {
        qapi_WLAN_Auth_Mode_e  wpa2 = QAPI_WLAN_AUTH_WPA2_PSK_E;
        qapi_WLAN_Crypt_Type_e aes  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE, &wpa2, sizeof(wpa2), FALSE);
        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE, &aes, sizeof(aes), FALSE);
        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE, pass, strlen(pass) + 1, FALSE);
    } else {
        qapi_WLAN_Auth_Mode_e  auth_none  = QAPI_WLAN_AUTH_NONE_E;
        qapi_WLAN_Crypt_Type_e crypt_none = QAPI_WLAN_CRYPT_NONE_E;
        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE, &auth_none, sizeof(auth_none), FALSE);
        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE, &crypt_none, sizeof(crypt_none), FALSE);
    }
    uint8_t zero_bssid[6] = {0};
    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BSSID, zero_bssid, 6, FALSE);
    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID, ssid, strlen(ssid), FALSE);
    qapi_WLAN_Commit(RTT_WLAN_DEV_ID);
    for (int w = 0; w < 100; w++) {
        if (CM_DEVICE_CONNECTED(dev)) break;
        qurt_thread_sleep(100);
    }
    if (!CM_DEVICE_CONNECTED(dev)) {
        printf("rtt_bench: reconnect timeout\r\n");
        return;
    }
    struct netif *nif = NULL;
    NETIF_FOREACH(nif) { break; }
    if (nif) {
        qurt_thread_sleep(1500);
        netif_set_addr(nif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
        dhcp_start(nif);
        int dhcp_ok = 0;
        for (int w = 0; w < 75 && !dhcp_ok; w++) {
            qurt_thread_sleep(100);
            if (dhcp_supplied_address(nif)) dhcp_ok = 1;
        }
        printf("rtt_bench: dhcp %s\r\n", dhcp_ok ? "ok" : "timeout");
    }
}

static QCLI_Command_Status_t cmd_rtt_bench(uint32_t Parameter_Count,
                                            QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 3) {
        printf("Usage: rtt_bench <mode> <ap_idx_list> <rounds> [ftms] [bw] [offset] [ssid] [password]\r\n");
        printf("  mode: 0=stay disconnected, 1=stay connected, 2=disconnect+reconnect each round\r\n");
        printf("  ap_idx_list: comma-separated g_ap_whitelist indices, e.g. 0,3\r\n");
        printf("  rounds: 1-%d\r\n", RTT_BENCH_MAX_ROUNDS);
        printf("  offset: override g_ap_offset (ps) for all APs this run; omit to use each AP's whitelist offset\r\n");
        printf("  ssid/password: required for mode=2 (qapi_WLAN_Get_Param cannot read back the\r\n");
        printf("    currently-connected SSID/passphrase); if omitted, falls back to the ssid/password\r\n");
        printf("    previously given to 'rtt_tcp_start <ip> <port> <ssid> [password]'\r\n");
        return QCLI_STATUS_USAGE_E;
    }

#ifdef NT_DEV_STA_ID
    extern dev_common_t *gpDevCommon;
    if (!gpDevCommon || !gpDevCommon->devp[NT_DEV_STA_ID]) {
        printf("rtt_bench: device not available\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    devh_t *dev = gpDevCommon->devp[NT_DEV_STA_ID];
#else
    extern devh_t *gdevp;
    devh_t *dev = gdevp;
#endif

    int mode = atoi((char *)Parameter_List[0].String_Value);
    if (mode < 0 || mode > 2) {
        printf("rtt_bench: invalid mode %d (must be 0/1/2)\r\n", mode);
        return QCLI_STATUS_ERROR_E;
    }

    int  ap_indices[RTT_BENCH_MAX_APS];
    int  ap_idx_cnt = 0;
    {
        char idx_buf[64];
        char *saveptr;
        strlcpy(idx_buf, (char *)Parameter_List[1].String_Value, sizeof(idx_buf));
        char *tok = strtok_r(idx_buf, ",", &saveptr);
        while (tok && ap_idx_cnt < RTT_BENCH_MAX_APS) {
            int idx = atoi(tok);
            if (idx < 0 || idx >= AP_WHITELIST_CNT) {
                printf("rtt_bench: ap index %d out of range (0-%d)\r\n", idx, AP_WHITELIST_CNT - 1);
                return QCLI_STATUS_ERROR_E;
            }
            ap_indices[ap_idx_cnt++] = idx;
            tok = strtok_r(NULL, ",", &saveptr);
        }
    }
    if (ap_idx_cnt == 0) {
        printf("rtt_bench: no valid AP indices given\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    const ap_whitelist_entry_t *bench_aps[RTT_BENCH_MAX_APS];
    int bench_ap_idx[RTT_BENCH_MAX_APS];
    int bench_ap_cnt = 0;
    for (int i = 0; i < ap_idx_cnt; i++) {
        const ap_whitelist_entry_t *wl = &g_ap_whitelist[ap_indices[i]];
        if (wl->assoc) {
            printf("rtt_bench: idx=%d is assoc-mode, skipped (bench only covers unassoc FTM)\r\n", ap_indices[i]);
            continue;
        }
        bench_aps[bench_ap_cnt]    = wl;
        bench_ap_idx[bench_ap_cnt] = ap_indices[i];
        bench_ap_cnt++;
    }
    if (bench_ap_cnt == 0) {
        printf("rtt_bench: no unassoc APs left after filtering\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    int rounds = atoi((char *)Parameter_List[2].String_Value);
    if (rounds < 1 || rounds > RTT_BENCH_MAX_ROUNDS) {
        printf("rtt_bench: rounds must be 1-%d\r\n", RTT_BENCH_MAX_ROUNDS);
        return QCLI_STATUS_ERROR_E;
    }
    uint8_t ftms       = (Parameter_Count >= 4) ? (uint8_t)atoi((char *)Parameter_List[3].String_Value) : 3;
    int     bw_override = (Parameter_Count >= 5) ? atoi((char *)Parameter_List[4].String_Value) : 0;
    int      offset_override_set = (Parameter_Count >= 6);
    uint32_t offset_override     = offset_override_set ? (uint32_t)atoi((char *)Parameter_List[5].String_Value) : 0;
    if (offset_override_set) printf("rtt_bench: offset override=%u for all APs\r\n", offset_override);

    char saved_ssid[33] = {0};
    char saved_pass[64] = {0};
    int  was_connected  = CM_DEVICE_CONNECTED(dev);
    if (mode != 0) {
        if (!was_connected) {
            printf("rtt_bench: mode %d requires an active hotspot connection; connect first (WLAN Connect)\r\n", mode);
            return QCLI_STATUS_ERROR_E;
        }
        if (mode == 2) {
            /* qapi_WLAN_Get_Param() has no GET handler for SSID/PASSPHRASE,
             * so the current connection's SSID/password can't be read back.
             * Require the caller to pass them, or fall back to whatever was
             * given to rtt_tcp_start earlier. */
            const char *ssid_arg = (Parameter_Count >= 7) ? (const char *)Parameter_List[6].String_Value : NULL;
            const char *pass_arg = (Parameter_Count >= 8) ? (const char *)Parameter_List[7].String_Value : "";
            if (ssid_arg && ssid_arg[0]) {
                strlcpy(saved_ssid, ssid_arg, sizeof(saved_ssid));
                strlcpy(saved_pass, pass_arg, sizeof(saved_pass));
            } else if (g_hotspot_ssid[0]) {
                strlcpy(saved_ssid, g_hotspot_ssid, sizeof(saved_ssid));
                strlcpy(saved_pass, g_hotspot_pass, sizeof(saved_pass));
            } else {
                printf("rtt_bench: mode 2 needs the hotspot ssid to reconnect each round; pass it as\r\n");
                printf("  rtt_bench 2 <ap_idx_list> <rounds> [ftms] [bw] [offset] <ssid> [password]\r\n");
                printf("  or run rtt_tcp_start <ip> <port> <ssid> [password] first\r\n");
                return QCLI_STATUS_ERROR_E;
            }
            printf("rtt_bench: using hotspot ssid=%s for per-round reconnect\r\n", saved_ssid);
        }
    } else if (was_connected) {
        rtt_bench_disconnect(dev);
    }

    printf("rtt_bench: mode=%d aps=%d rounds=%d ftms=%u\r\n", mode, bench_ap_cnt, rounds, ftms);

    if (!g_tcp_ap_sem) g_tcp_ap_sem = xSemaphoreCreateBinary();

    static int32_t dist_mm[RTT_BENCH_MAX_APS][RTT_BENCH_MAX_ROUNDS];
    static uint8_t dist_ok[RTT_BENCH_MAX_APS][RTT_BENCH_MAX_ROUNDS];
    /* Same BSSID-keyed K*MAD round history rtt_range/sap_demo read; recorded
     * alongside the raw value so the summary can show whether the round
     * filter actually improves this AP's mean/std over the raw numbers. */
    static int32_t smoothed_mm[RTT_BENCH_MAX_APS][RTT_BENCH_MAX_ROUNDS];
    static uint8_t low_conf[RTT_BENCH_MAX_APS][RTT_BENCH_MAX_ROUNDS];

    /* Every AP after the first gets a 500ms settle gap for free from the
     * previous iteration's sleep below; give the very first AP the same
     * window here, or its first attempt eats a full session timeout while
     * the HAL BSS-add + RXP filter switch is still settling. */
    qurt_thread_sleep(500);

    for (int r = 0; r < rounds; r++) {
        if (mode == 2) rtt_bench_disconnect(dev);

        char line[192];
        int  lpos = snprintf(line, sizeof(line), "round %d:", r);

        for (int ai = 0; ai < bench_ap_cnt; ai++) {
            const ap_whitelist_entry_t *wl = bench_aps[ai];
            uint8_t  use_bw = bw_override ? (uint8_t)bw_override : (wl->forced_bw ? wl->forced_bw : 4);
            uint32_t saved_offset = g_ap_offset;
            if (offset_override_set) g_ap_offset = offset_override;
            else if (wl->ap_offset_ps) g_ap_offset = wl->ap_offset_ps;

            unassoc_ftm_force_clear_aps();
            nt_unassoc_ftm_add_ap(wl->bssid, RTT_BENCH_CHANNEL, 0.0f, 0.0f);

            xSemaphoreTake(g_tcp_ap_sem, 0);
            g_tcp_ap_dist_mm   = -1;
            g_tcp_ap_status    = 1;
            g_tcp_ap_expect_cb = 1;
            int rc = nt_unassoc_ftm_start(dev, ftms, use_bw, _tcp_range_ap_done_cb, NULL);
            if (rc != 0) {
                qurt_thread_sleep(500);
                rc = nt_unassoc_ftm_start(dev, ftms, use_bw, _tcp_range_ap_done_cb, NULL);
                if (rc != 0) g_tcp_ap_expect_cb = 0;
            }
            /* Must exceed the worst-case single-retry time (2*watchdog=16000ms),
             * not just the session timeout, or this reaches the next AP's
             * clear_aps() while the previous retry is still MEASURING. */
            if (rc == 0)
                xSemaphoreTake(g_tcp_ap_sem, pdMS_TO_TICKS(UNASSOC_FTM_SESSION_TIMEOUT_MS + 2000));
            g_tcp_ap_expect_cb = 0;
            g_ap_offset = saved_offset;

            const unassoc_ftm_ap_entry_t *uap = nt_unassoc_ftm_get_ap(0);
            uint8_t ok = (uap && uap->measured) ? 1 : 0;
            int32_t d  = ok ? ap_whitelist_apply_cal(wl, (int32_t)(int64_t)uap->distance_mm) : 0;
            dist_mm[ai][r] = d;
            dist_ok[ai][r] = ok;

            int32_t sd = d;
            uint8_t lc = 0;
            if (ok) {
                const unassoc_ftm_bssid_history_t *hist = nt_unassoc_ftm_get_history(wl->bssid);
                if (hist) {
                    sd = ap_whitelist_apply_cal(wl, (int32_t)hist->smoothed_distance_mm);
                    lc = hist->low_confidence;
                }
            }
            smoothed_mm[ai][r] = sd;
            low_conf[ai][r]    = lc;

            int n = ok
                ? snprintf(line + lpos, sizeof(line) - lpos, " idx%d=%dcm(sm=%dcm%s)",
                           bench_ap_idx[ai], (int)(d / 10), (int)(sd / 10), lc ? ",lc" : "")
                : snprintf(line + lpos, sizeof(line) - lpos, " idx%d=fail", bench_ap_idx[ai]);
            if (n > 0) lpos += n;

            qurt_thread_sleep(500);
        }
        printf("rtt_bench: %s\r\n", line);

        if (mode == 2) rtt_bench_reconnect(dev, saved_ssid, saved_pass);
    }

    printf("rtt_bench: ===== summary (mode=%d rounds=%d) =====\r\n", mode, rounds);
    for (int ai = 0; ai < bench_ap_cnt; ai++) {
        int32_t vals[RTT_BENCH_MAX_ROUNDS];
        int32_t svals[RTT_BENCH_MAX_ROUNDS];
        int n = 0, fail = 0, lc_cnt = 0;
        for (int r = 0; r < rounds; r++) {
            if (dist_ok[ai][r]) {
                vals[n]  = dist_mm[ai][r];
                svals[n] = smoothed_mm[ai][r];
                if (low_conf[ai][r]) lc_cnt++;
                n++;
            } else fail++;
        }
        if (n == 0) {
            printf("rtt_bench: idx=%d n=0 fail=%d (all rounds failed)\r\n", bench_ap_idx[ai], fail);
            continue;
        }
        for (int i = 1; i < n; i++) {
            int32_t key = vals[i];
            int j = i - 1;
            while (j >= 0 && vals[j] > key) { vals[j + 1] = vals[j]; j--; }
            vals[j + 1] = key;
        }
        for (int i = 1; i < n; i++) {
            int32_t key = svals[i];
            int j = i - 1;
            while (j >= 0 && svals[j] > key) { svals[j + 1] = svals[j]; j--; }
            svals[j + 1] = key;
        }
        int32_t median = (n % 2) ? vals[n / 2] : (vals[n / 2 - 1] + vals[n / 2]) / 2;
        double sum = 0;
        for (int i = 0; i < n; i++) sum += vals[i];
        double mean = sum / n;
        double var = 0;
        for (int i = 0; i < n; i++) { double diff = vals[i] - mean; var += diff * diff; }
        double std = (n > 1) ? sqrt(var / (n - 1)) : 0;

        int32_t smedian = (n % 2) ? svals[n / 2] : (svals[n / 2 - 1] + svals[n / 2]) / 2;
        double ssum = 0;
        for (int i = 0; i < n; i++) ssum += svals[i];
        double smean = ssum / n;
        double svar = 0;
        for (int i = 0; i < n; i++) { double diff = svals[i] - smean; svar += diff * diff; }
        double sstd = (n > 1) ? sqrt(svar / (n - 1)) : 0;

        printf("rtt_bench: idx=%d n=%d fail=%d raw: mean=%dcm median=%dcm std=%dcm\r\n",
               bench_ap_idx[ai], n, fail, (int)(mean / 10), (int)(median / 10), (int)(std / 10));
        printf("rtt_bench: idx=%d n=%d fail=%d kmad: mean=%dcm median=%dcm std=%dcm low_conf=%d/%d\r\n",
               bench_ap_idx[ai], n, fail, (int)(smean / 10), (int)(smedian / 10), (int)(sstd / 10), lc_cnt, n);
    }

    return QCLI_STATUS_SUCCESS_E;
}

/* HT40 secondary→primary channel map (5 GHz UNII-1/2/2e/3).
 * QAPI bss->channel may report the secondary (extension) channel instead of
 * the primary channel when the AP is operating in HT40+ or HT40- mode.
 * Returns primary channel; if ch is already a primary, returns it unchanged. */
static uint8_t bss_primary_channel(uint8_t ch)
{
    /* HT40+ pairs: primary = secondary - 4 */
    static const uint8_t sec_to_pri[] = {
        40, 36,   /* UNII-1 HT40+ */
        48, 44,   /* UNII-1 HT40+ */
        56, 52,   /* UNII-2 HT40+ */
        64, 60,   /* UNII-2 HT40+ */
       104,100,   /* UNII-2e HT40+ */
       112,108,
       120,116,
       128,124,
       136,132,
       153,149,   /* UNII-3 HT40+ */
       161,157,
    };
    for (int i = 0; i < (int)(sizeof(sec_to_pri)/sizeof(sec_to_pri[0])); i += 2) {
        if (ch == sec_to_pri[i]) return sec_to_pri[i+1];
    }
    return ch;
}

static void tcp_do_scan(int sock)
{
    qapi_WLAN_Scan_Comp_Evt_t hdr = {0};
    int16_t bss_cnt = 0;

    printf(TCP_REPORT_TAG "scanning...\r\n");
    qapi_WLAN_Start_Scan(RTT_WLAN_DEV_ID, NULL);
    qapi_WLAN_Get_Scan_Results(RTT_WLAN_DEV_ID, &hdr, &bss_cnt);
    bss_cnt = hdr.num_bss_cur;

    if (bss_cnt <= 0) {
        printf(TCP_REPORT_TAG "scan: 0 APs found\r\n");
        return;
    }

    qapi_WLAN_Scan_Comp_Evt_t *evt = malloc(
        sizeof(qapi_WLAN_Scan_Comp_Evt_t) +
        bss_cnt * sizeof(qapi_WLAN_BSS_Scan_Info_t));
    if (!evt) return;

    qapi_WLAN_Get_Scan_Results(RTT_WLAN_DEV_ID, evt, &bss_cnt);

    int cache_cnt = bss_cnt < RTT_SCAN_CACHE_MAX ? bss_cnt : RTT_SCAN_CACHE_MAX;
    memscpy(g_scan_cache, sizeof(g_scan_cache),
            evt->scan_bss_info, cache_cnt * sizeof(qapi_WLAN_BSS_Scan_Info_t));
    g_scan_cache_cnt = cache_cnt;

    static const uint8_t rtt_ch[] = {36, 40, 44, 48, 1, 6, 11};
    int sent = 0;

    int json_sz = 64 + bss_cnt * 120;
    char *line = malloc(json_sz);
    if (!line) { free(evt); return; }

    int pos = 0;
    pos += snprintf(line + pos, json_sz - pos,
                    "{\"type\":\"scan_result\",\"aps\":[");

    for (int i = 0; i < bss_cnt && pos < json_sz - 120; i++) {
        qapi_WLAN_BSS_Scan_Info_t *bss = &evt->scan_bss_info[i];
        uint8_t pri_ch = bss_primary_channel(bss->channel);
        int ch_ok = 0;
        for (int c = 0; c < (int)(sizeof(rtt_ch)/sizeof(rtt_ch[0])); c++) {
            if (pri_ch == rtt_ch[c]) { ch_ok = 1; break; }
        }
        if (!ch_ok) continue;
        char ssid[33] = {0};
        int slen = bss->ssid_Length < 32 ? bss->ssid_Length : 32;
        memscpy(ssid, sizeof(ssid), bss->ssid, slen);
        if (strncmp(ssid, "rtt-demo", 8) != 0) continue;
        pos += snprintf(line + pos, json_sz - pos,
                        "%s{\"ssid\":\"%s\","
                        "\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                        "\"channel\":%d,"
                        "\"rssi\":-%d}",
                        sent > 0 ? "," : "",
                        ssid,
                        bss->bssid[0], bss->bssid[1], bss->bssid[2],
                        bss->bssid[3], bss->bssid[4], bss->bssid[5],
                        pri_ch, bss->rssi);
        sent++;
    }

    for (int i = 0; i < bss_cnt && pos < json_sz - 120; i++) {
        qapi_WLAN_BSS_Scan_Info_t *bss = &evt->scan_bss_info[i];
        uint8_t pri_ch = bss_primary_channel(bss->channel);
        char ssid[33] = {0};
        int slen = bss->ssid_Length < 32 ? bss->ssid_Length : 32;
        memscpy(ssid, sizeof(ssid), bss->ssid, slen);
        int ch_ok = 0;
        for (int c = 0; c < (int)(sizeof(rtt_ch)/sizeof(rtt_ch[0])); c++) {
            if (pri_ch == rtt_ch[c]) { ch_ok = 1; break; }
        }
        if (ch_ok && strncmp(ssid, "rtt-demo", 8) == 0) continue;
        pos += snprintf(line + pos, json_sz - pos,
                        "%s{\"ssid\":\"%s\","
                        "\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                        "\"channel\":%d,"
                        "\"rssi\":-%d}",
                        sent > 0 ? "," : "",
                        ssid,
                        bss->bssid[0], bss->bssid[1], bss->bssid[2],
                        bss->bssid[3], bss->bssid[4], bss->bssid[5],
                        pri_ch, bss->rssi);
        sent++;
    }

    snprintf(line + pos, json_sz - pos, "]}");
    tcp_send_line(sock, line);
    printf(TCP_REPORT_TAG "scan sent: %d APs total (%d bss_cnt)\r\n", sent, bss_cnt);
    free(line);
    free(evt);
}

static void tcp_session(int sock)
{
    if (!g_tcp_range_sem)
        g_tcp_range_sem = xSemaphoreCreateBinary();
    if (!g_rtt_sync_sem)
        g_rtt_sync_sem = xSemaphoreCreateBinary();

    nt_unassoc_ftm_clear_aps();
    g_tcp_ap_cnt = 0;

    if (g_pending_result_valid) {
        char *p = g_pending_result;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            tcp_send_line(sock, p);
            printf(TCP_REPORT_TAG "pending result delivered: %s\r\n", p);
            if (!nl) break;
            *nl = '\n';
            p = nl + 1;
        }
        g_pending_result_valid = 0;
    }

    qurt_thread_sleep(500);  /* let TCP session stabilize before scan */
    if (g_tcp_ap_cnt == 0)
        tcp_do_scan(sock);

    static char rx_buf[512];

    while (!g_tcp_stop) {
        memset(rx_buf, 0, sizeof(rx_buf));
        int total = 0;
        while (total < (int)sizeof(rx_buf) - 1 && !g_tcp_stop) {
            int n = recv(sock, rx_buf + total, 1, 0);
            if (n == 0) { printf(TCP_REPORT_TAG "connection closed\r\n"); return; }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                printf(TCP_REPORT_TAG "recv error %d\r\n", errno);
                return;
            }
            if (rx_buf[total] == '\n') { rx_buf[total] = 0; break; }
            total++;
        }

        printf(TCP_REPORT_TAG "recv: %s\r\n", rx_buf[0] ? rx_buf : "(empty/timeout)");

        if (strcmp(rx_buf, "rtt_scan") == 0) {
            tcp_do_scan(sock);

        } else if (strncmp(rx_buf, "rtt_ap_add ", 11) == 0 || rx_buf[0] == '{') {
            char     bssid_str[18] = {0};
            uint8_t  bssid[6]      = {0};
            int      ch            = 0;
            int      assoc_flag    = 0;
            char     ssid_arg[33]  = {0};
            char     pass_arg[64]  = {0};
            uint32_t wkk_offset    = 0;
            uint8_t  json_bw       = 0;
            int      parse_ok      = 0;

            if (rx_buf[0] != '{') {
                char x_str[16] = {0}, y_str[16] = {0};
                unsigned int v[6] = {0};
                int n_base = sscanf(rx_buf + 11, "%17s %d %15s %15s",
                                    bssid_str, &ch, x_str, y_str);
                if (n_base == 4) {
                    const char *p = rx_buf + 11;
                    int tok = 0;
                    while (*p && tok < 4) {
                        while (*p && *p != ' ') p++;
                        while (*p == ' ') p++;
                        tok++;
                    }
                    if (*p)
                        sscanf(p, "%d %32s %63s", &assoc_flag, ssid_arg, pass_arg);
                }
                if (n_base == 4
                    && sscanf(bssid_str, "%x:%x:%x:%x:%x:%x",
                              &v[0],&v[1],&v[2],&v[3],&v[4],&v[5]) == 6) {
                    for (int i = 0; i < 6; i++) bssid[i] = (uint8_t)v[i];
                    parse_ok = 1;
                }
            } else {
                #define JSON_STR(key, dst, dsz) do { \
                    const char *_k = "\"" key "\":\""; \
                    const char *_p = strstr(rx_buf, _k); \
                    if (_p) { \
                        _p += strlen(_k); \
                        int _i = 0; \
                        while (*_p && *_p != '"' && _i < (dsz)-1) (dst)[_i++] = *_p++; \
                        (dst)[_i] = '\0'; \
                    } \
                } while(0)

                #define JSON_INT(key, dst) do { \
                    const char *_k = "\"" key "\":"; \
                    const char *_p = strstr(rx_buf, _k); \
                    if (_p) { _p += strlen(_k); (dst) = atoi(_p); } \
                } while(0)

                char mode_str[16] = {0}, sec_str[16] = {0};
                int bw_int = 0;

                JSON_STR("bssid",    bssid_str, sizeof(bssid_str));
                JSON_INT("channel",  ch);
                JSON_INT("bw",       bw_int);
                JSON_STR("ssid",     ssid_arg,  sizeof(ssid_arg));
                JSON_STR("mode",     mode_str,  sizeof(mode_str));
                JSON_STR("security", sec_str,   sizeof(sec_str));
                JSON_STR("password", pass_arg,  sizeof(pass_arg));

                #undef JSON_STR
                #undef JSON_INT

                if (strcmp(mode_str, "assoc") == 0) assoc_flag = 1;

                if (assoc_flag && sec_str[0] && strcmp(sec_str, "wpa2") != 0)
                    strlcpy(pass_arg, "open", sizeof(pass_arg));
                if (assoc_flag && !sec_str[0] && !pass_arg[0])
                    strlcpy(pass_arg, "open", sizeof(pass_arg));

                json_bw = (bw_int > 0 && bw_int < 256) ? (uint8_t)bw_int : 0;

                unsigned int v[6] = {0};
                if (bssid_str[0]
                    && sscanf(bssid_str, "%x:%x:%x:%x:%x:%x",
                              &v[0],&v[1],&v[2],&v[3],&v[4],&v[5]) == 6) {
                    for (int i = 0; i < 6; i++) bssid[i] = (uint8_t)v[i];
                    parse_ok = 1;
                }
                printf(TCP_REPORT_TAG "ap_add(JSON): bssid=%s ch=%d bw=%d ssid=%s mode=%s sec=%s\r\n",
                       bssid_str, ch, json_bw, ssid_arg, mode_str, sec_str);
            }

            if (parse_ok) {
                const ap_whitelist_entry_t *wl = ap_whitelist_lookup(bssid);
                if (!wl && ssid_arg[0])
                    wl = ap_whitelist_lookup_ssid(ssid_arg);
                if (!wl) {
                    char cached_ssid[33] = {0};
                    for (int si = 0; si < g_scan_cache_cnt; si++) {
                        if (memcmp(g_scan_cache[si].bssid, bssid, 6) == 0) {
                            int slen = g_scan_cache[si].ssid_Length < 32
                                       ? g_scan_cache[si].ssid_Length : 32;
                            memscpy(cached_ssid, sizeof(cached_ssid), g_scan_cache[si].ssid, slen);
                            cached_ssid[slen] = '\0';
                            break;
                        }
                    }
                    if (cached_ssid[0])
                        wl = ap_whitelist_lookup_ssid(cached_ssid);
                    if (wl)
                        printf(TCP_REPORT_TAG "ap_add: ssid-keyword fallback matched \"%s\"\r\n", cached_ssid);
                }
                uint8_t final_bw = json_bw;
                if (wl) {
                    assoc_flag = wl->assoc;
                    wkk_offset = wl->ap_offset_ps;
                    if (wl->forced_bw) final_bw = wl->forced_bw;
                    if (wl->ssid[0])
                        strlcpy(ssid_arg, wl->ssid, sizeof(ssid_arg));
                    else if (!ssid_arg[0]) {
                        for (int si = 0; si < g_scan_cache_cnt; si++) {
                            if (memcmp(g_scan_cache[si].bssid, bssid, 6) == 0) {
                                int slen = g_scan_cache[si].ssid_Length < 32
                                           ? g_scan_cache[si].ssid_Length : 32;
                                memscpy(ssid_arg, sizeof(ssid_arg), g_scan_cache[si].ssid, slen);
                                ssid_arg[slen] = '\0';
                                break;
                            }
                        }
                    }
                    if (wl->password[0])
                        strlcpy(pass_arg, wl->password, sizeof(pass_arg));
                    printf(TCP_REPORT_TAG "ap_add: whitelist hit bssid=%s offset=%u assoc=%d forced_bw=%d(final=%d)\r\n",
                           bssid_str, wkk_offset, assoc_flag, wl->forced_bw, final_bw);
                }

                if (nt_unassoc_ftm_add_ap(bssid, (uint8_t)ch, 0.0f, 0.0f) == 0) {
                    printf(TCP_REPORT_TAG "ap_add ok: %s ch=%d assoc=%d bw=%d ssid=%s\r\n",
                           bssid_str, ch, assoc_flag, final_bw, ssid_arg);
                    for (int j = 0; j < g_tcp_ap_cnt; j++) {
                        if (memcmp(g_tcp_aps[j].bssid, bssid, 6) == 0) {
                            g_tcp_aps[j].channel      = (uint8_t)ch;
                            g_tcp_aps[j].assoc        = assoc_flag;
                            g_tcp_aps[j].ap_offset_ps = wkk_offset;
                            g_tcp_aps[j].forced_bw    = final_bw;
                            strlcpy(g_tcp_aps[j].ssid,     ssid_arg, sizeof(g_tcp_aps[j].ssid));
                            strlcpy(g_tcp_aps[j].password, pass_arg, sizeof(g_tcp_aps[j].password));
                            g_tcp_aps[j].x_m = 0.0f;
                            g_tcp_aps[j].y_m = 0.0f;
                            goto next_cmd;
                        }
                    }
                    if (g_tcp_ap_cnt < RTT_TCP_MAX_APS) {
                        memscpy(g_tcp_aps[g_tcp_ap_cnt].bssid, 6, bssid, 6);
                        g_tcp_aps[g_tcp_ap_cnt].channel      = (uint8_t)ch;
                        g_tcp_aps[g_tcp_ap_cnt].assoc        = assoc_flag;
                        g_tcp_aps[g_tcp_ap_cnt].ap_offset_ps = wkk_offset;
                        g_tcp_aps[g_tcp_ap_cnt].forced_bw    = final_bw;
                        strlcpy(g_tcp_aps[g_tcp_ap_cnt].ssid,     ssid_arg, sizeof(g_tcp_aps[g_tcp_ap_cnt].ssid));
                        strlcpy(g_tcp_aps[g_tcp_ap_cnt].password, pass_arg, sizeof(g_tcp_aps[g_tcp_ap_cnt].password));
                        g_tcp_aps[g_tcp_ap_cnt].x_m = 0.0f;
                        g_tcp_aps[g_tcp_ap_cnt].y_m = 0.0f;
                        g_tcp_ap_cnt++;
                    }
                } else {
                    printf(TCP_REPORT_TAG "ap_add failed (table full?)\r\n");
                }
            } else {
                printf(TCP_REPORT_TAG "ap_add: bad format\r\n");
            }

        } else if (strncmp(rx_buf, "rtt_locate", 10) == 0) {
            uint8_t ftms = 8, bw = 9;
            sscanf(rx_buf + 10, " %hhu %hhu", &ftms, &bw);
            if (g_offset_user_set) { g_offset_user_set = 0; printf(TCP_REPORT_TAG "rtt_locate: whitelist priority restored\r\n"); }
            printf(TCP_REPORT_TAG "rtt_locate ftms=%d bw=%d ap_cnt=%d\r\n",
                   ftms, bw, g_tcp_ap_cnt);

            if (!g_tcp_ap_sem)
                g_tcp_ap_sem = xSemaphoreCreateBinary();

#ifdef NT_DEV_STA_ID
            extern dev_common_t *gpDevCommon;
            #define _DEV_ ((gpDevCommon && gpDevCommon->devp[NT_DEV_STA_ID]) \
                            ? gpDevCommon->devp[NT_DEV_STA_ID] : NULL)
#else
            extern devh_t *gdevp;
            #define _DEV_ gdevp
#endif
            extern qapi_Status_t wmi_disconnect(void);
            extern qapi_Status_t wmi_connect(void);

            #define LOC_MAX_RESULTS 8
            char loc_results[LOC_MAX_RESULTS][256];
            int  loc_cnt = 0;

            char saved_hotspot_ssid[33]   = {0};
            char saved_hotspot_pass[64]   = {0};
            {
                uint32_t ssid_len = sizeof(saved_hotspot_ssid) - 1;
                qapi_WLAN_Get_Param(RTT_WLAN_DEV_ID,
                                    __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                    __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                                    saved_hotspot_ssid, &ssid_len);
                uint32_t pass_len = sizeof(saved_hotspot_pass) - 1;
                qapi_WLAN_Get_Param(RTT_WLAN_DEV_ID,
                                    __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                    __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                                    saved_hotspot_pass, &pass_len);
            }

            int was_connected = CM_DEVICE_CONNECTED(_DEV_);
            ip4_addr_t saved_ip = {0}, saved_nm = {0}, saved_gw = {0};
            if (was_connected) {
                struct netif *nif_save = NULL;
                NETIF_FOREACH(nif_save) { break; }
                if (nif_save) {
                    saved_ip = *netif_ip4_addr(nif_save);
                    saved_nm = *netif_ip4_netmask(nif_save);
                    saved_gw = *netif_ip4_gw(nif_save);
                }
                printf(TCP_REPORT_TAG "disconnecting from hotspot before FTM\r\n");
                wmi_disconnect();
                for (int w = 0; w < 50; w++) {
                    if (!CM_DEVICE_CONNECTED(_DEV_)) break;
                    qurt_thread_sleep(10);
                }
                printf(TCP_REPORT_TAG "hotspot disconnected\r\n");
            }

            for (int ai = 0; ai < g_tcp_ap_cnt && loc_cnt < LOC_MAX_RESULTS; ai++) {
                tcp_ap_entry_t *ap = &g_tcp_aps[ai];
                if (!ap->assoc) continue;

                printf(TCP_REPORT_TAG "locate[%d]: connected FTM to %s ssid=%s\r\n",
                       ai, ap->ssid[0] ? ap->ssid : "?", ap->ssid);

                if (strcmp(ap->password, "open") == 0) {
                    qapi_WLAN_Auth_Mode_e auth_none = QAPI_WLAN_AUTH_NONE_E;
                    qapi_WLAN_Crypt_Type_e crypt_none = QAPI_WLAN_CRYPT_NONE_E;
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                                        &auth_none, sizeof(auth_none), FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                                        &crypt_none, sizeof(crypt_none), FALSE);
                } else {
                    qapi_WLAN_Auth_Mode_e wpa_ver = QAPI_WLAN_AUTH_WPA2_PSK_E;
                    qapi_WLAN_Crypt_Type_e cipher  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                                        &wpa_ver, sizeof(wpa_ver), FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                                        &cipher, sizeof(cipher), FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                                        ap->password, strlen(ap->password) + 1, FALSE);
                }
                memscpy(g_tcp_current_bssid, 6, ap->bssid, 6);
                strlcpy(g_tcp_current_ssid, ap->ssid, sizeof(g_tcp_current_ssid));
                qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                    __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                    __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                                    ap->ssid, strlen(ap->ssid), FALSE);
                {
                    uint8_t zero_bssid[6] = {0};
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BSSID,
                                        zero_bssid, 6, FALSE);
                }
                qapi_WLAN_Commit(RTT_WLAN_DEV_ID);

                int conn_ok = 0;
                for (int w = 0; w < 100; w++) {
                    if (CM_DEVICE_CONNECTED(_DEV_)) { conn_ok = 1; break; }
                    qurt_thread_sleep(100);
                }
                if (!conn_ok) {
                    printf(TCP_REPORT_TAG "locate[%d]: connect failed, skipping\r\n", ai);
                    snprintf(loc_results[loc_cnt++], 256,
                             "{\"type\":\"ftm_result\",\"status\":1,"
                             "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                             "\"ssid\":\"%s\",\"distance_mm\":-1,"
                             "\"distance_std_dev_mm\":0,\"rssi\":0,"
                             "\"num_attempted_measurements\":0,"
                             "\"num_successful_measurements\":0,"
                             "\"ranging_timestamp_ms\":%u}",
                             ap->bssid[0], ap->bssid[1], ap->bssid[2],
                             ap->bssid[3], ap->bssid[4], ap->bssid[5],
                             ap->ssid,
                             (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
                    qapi_WLAN_Disconnect(RTT_WLAN_DEV_ID);
                    qurt_thread_sleep(500);
                    continue;
                }
                printf(TCP_REPORT_TAG "locate[%d]: connected, starting rtt_start\r\n", ai);

                g_rtt_index = 0;
                g_ftm_number = ftms;
                if (!g_rtt_sync_sem) g_rtt_sync_sem = xSemaphoreCreateBinary();
                xSemaphoreTake(g_rtt_sync_sem, 0);
                g_rtt_status = -1;
                usr_ftm ftm_cfg = g_cfg;
                ftm_cfg.ftm_mode = FTM_INITIATOR;
                ftm_cfg.ftms_per_burst = ftms;
                uint32_t saved_ap_offset = g_ap_offset;
                if (ap->ap_offset_ps) {
                    g_ap_offset = ap->ap_offset_ps;
                    printf(TCP_REPORT_TAG "locate[%d]: using per-AP offset=%u ps\r\n", ai, g_ap_offset);
                }
                wmi_send_cmd(WMI_SET_RTT_CFG, &ftm_cfg, sizeof(ftm_cfg));
                wmi_send_cmd(WMI_SEND_FTM_FRAME, NULL, 0);
                xSemaphoreTake(g_rtt_sync_sem, pdMS_TO_TICKS(5000));
                g_ap_offset = saved_ap_offset;

                int32_t dist_mm = (g_last_rtt_distance_mm >= -0x7FFFFFFFLL &&
                                   g_last_rtt_distance_mm <= 0x7FFFFFFF)
                                  ? (int32_t)g_last_rtt_distance_mm : -1;
                printf(TCP_REPORT_TAG "locate[%d]: rtt_start done dist=%d mm\r\n", ai, dist_mm);

                snprintf(loc_results[loc_cnt++], 256,
                         "{\"type\":\"ftm_result\",\"status\":%d,"
                         "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                         "\"ssid\":\"%s\",\"distance_mm\":%d,"
                         "\"distance_std_dev_mm\":%d,\"rssi\":0,"
                         "\"num_attempted_measurements\":%d,"
                         "\"num_successful_measurements\":%d,"
                         "\"ranging_timestamp_ms\":%u}",
                         (dist_mm == -1) ? 1 : 0,
                         ap->bssid[0], ap->bssid[1], ap->bssid[2],
                         ap->bssid[3], ap->bssid[4], ap->bssid[5],
                         ap->ssid, dist_mm,
                         rtt_calc_std_dev_mm(),
                         (int)g_ftm_number, (int)g_rtt_index,
                         (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));

                qapi_WLAN_Disconnect(RTT_WLAN_DEV_ID);
                for (int w = 0; w < 30; w++) {
                    if (!CM_DEVICE_CONNECTED(_DEV_)) break;
                    qurt_thread_sleep(100);
                }
            }

            int has_unassoc = 0;
            for (int ai = 0; ai < g_tcp_ap_cnt; ai++) {
                if (!g_tcp_aps[ai].assoc) { has_unassoc = 1; break; }
            }
            int unassoc_ap_cnt = 0;
            for (int ai = 0; ai < g_tcp_ap_cnt; ai++)
                if (!g_tcp_aps[ai].assoc) unassoc_ap_cnt++;

            if (has_unassoc) {
                /* Run each unassoc AP individually so per-AP offset is applied correctly */
                for (int ai = 0; ai < g_tcp_ap_cnt; ai++) {
                    if (g_tcp_aps[ai].assoc) continue;

                    /* Wait for state machine to settle between APs (temp: 200->500ms, reduce AGC/CFR residual-state cross-AP interference) */
                    qurt_thread_sleep(500);

                    uint8_t use_bw = g_tcp_aps[ai].forced_bw ? g_tcp_aps[ai].forced_bw : bw;
                    uint32_t saved_offset = g_ap_offset;
                    if (g_tcp_aps[ai].ap_offset_ps) {
                        g_ap_offset = g_tcp_aps[ai].ap_offset_ps;
                        printf(TCP_REPORT_TAG "unassoc[%d]: per-AP offset=%u bw=%u\r\n", ai, g_ap_offset, use_bw);
                    }

                    unassoc_ftm_force_clear_aps();
                    nt_unassoc_ftm_add_ap(g_tcp_aps[ai].bssid,
                                         g_tcp_aps[ai].channel,
                                         g_tcp_aps[ai].x_m,
                                         g_tcp_aps[ai].y_m);

                    xSemaphoreTake(g_tcp_ap_sem, 0);
                    g_tcp_ap_dist_mm = -1;
                    g_tcp_ap_status  = 1;
                    g_tcp_ap_expect_cb = 1;
                    printf(TCP_REPORT_TAG "unassoc[%d]: start ftms=%d bw=%d\r\n", ai, ftms, use_bw);
                    int rc = nt_unassoc_ftm_start(_DEV_, ftms, use_bw, _tcp_range_ap_done_cb, NULL);
                    if (rc != 0) {
                        /* State machine may still be MEASURING from previous AP; retry after brief wait */
                        printf(TCP_REPORT_TAG "unassoc[%d]: ftm_start failed rc=%d, retrying...\r\n", ai, rc);
                        qurt_thread_sleep(500);
                        rc = nt_unassoc_ftm_start(_DEV_, ftms, use_bw, _tcp_range_ap_done_cb, NULL);
                        if (rc != 0) {
                            printf(TCP_REPORT_TAG "unassoc[%d]: ftm_start retry also failed rc=%d\r\n", ai, rc);
                            g_tcp_ap_expect_cb = 0;
                        }
                    }
                    /* Must exceed the worst-case single-retry time
                     * (2*watchdog=16000ms), or this reaches the next AP's
                     * clear_aps() while the previous retry is still MEASURING. */
                    if (rc == 0)
                        xSemaphoreTake(g_tcp_ap_sem, pdMS_TO_TICKS(UNASSOC_FTM_SESSION_TIMEOUT_MS + 2000));
                    g_tcp_ap_expect_cb = 0;

                    g_ap_offset = saved_offset;

                    int32_t dist;
                    int     st;
                    {
                        const unassoc_ftm_ap_entry_t *uap = nt_unassoc_ftm_get_ap(0);
                        int32_t d = uap ? ap_whitelist_apply_cal(ap_whitelist_lookup(g_tcp_aps[ai].bssid),
                                                                  (int32_t)(int64_t)uap->distance_mm) : -1;
                        if (uap && uap->measured) {
                            dist = d;
                            st   = 0;
                        } else {
                            dist = -1;
                            st   = 1;
                        }
                    }
                    printf(TCP_REPORT_TAG "unassoc[%d]: dist=%d mm status=%d\r\n", ai, dist, st);
                    if (loc_cnt < LOC_MAX_RESULTS) {
                        snprintf(loc_results[loc_cnt++], 256,
                                 "{\"type\":\"ftm_result\",\"status\":%d,"
                                 "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                                 "\"ssid\":\"%s\",\"distance_mm\":%d,"
                                 "\"distance_std_dev_mm\":0,\"rssi\":0,"
                                 "\"num_attempted_measurements\":%d,"
                                 "\"num_successful_measurements\":%d,"
                                 "\"ranging_timestamp_ms\":%u}",
                                 st,
                                 g_tcp_aps[ai].bssid[0], g_tcp_aps[ai].bssid[1],
                                 g_tcp_aps[ai].bssid[2], g_tcp_aps[ai].bssid[3],
                                 g_tcp_aps[ai].bssid[4], g_tcp_aps[ai].bssid[5],
                                 g_tcp_aps[ai].ssid, dist,
                                 (int)g_ftm_number, (int)g_rtt_index,
                                 (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
                    }
                }
            }

            if (was_connected) {
                printf(TCP_REPORT_TAG "reconnecting to hotspot...\r\n");
                {
                    qapi_WLAN_Auth_Mode_e wpa2 = QAPI_WLAN_AUTH_WPA2_PSK_E;
                    qapi_WLAN_Crypt_Type_e aes  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                                        &wpa2, sizeof(wpa2), FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                                        &aes, sizeof(aes), FALSE);
                    if (saved_hotspot_pass[0]) {
                        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                                            saved_hotspot_pass,
                                            strlen(saved_hotspot_pass) + 1, FALSE);
                    } else if (g_hotspot_pass[0]) {
                        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                                            g_hotspot_pass,
                                            strlen(g_hotspot_pass) + 1, FALSE);
                    }
                    uint8_t zero_bssid[6] = {0};
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BSSID,
                                        zero_bssid, 6, FALSE);
                    const char *use_ssid = saved_hotspot_ssid[0] ? saved_hotspot_ssid : g_hotspot_ssid;
                    if (use_ssid[0]) {
                        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                                            use_ssid,
                                            strlen(use_ssid), FALSE);
                        printf(TCP_REPORT_TAG "reconnecting to ssid=%s\r\n", use_ssid);
                    }
                    qapi_WLAN_Commit(RTT_WLAN_DEV_ID);
                    for (int w = 0; w < 100; w++) {
                        if (CM_DEVICE_CONNECTED(_DEV_)) break;
                        qurt_thread_sleep(100);
                    }
                }
                int dhcp_ok = 0;
                struct netif *nif = NULL;
                NETIF_FOREACH(nif) { break; }
                if (nif) {
                    if (!ip4_addr_isany_val(saved_ip)) {
                        netif_set_addr(nif, &saved_ip, &saved_nm, &saved_gw);
                        char ipbuf[16];
                        ip4addr_ntoa_r(&saved_ip, ipbuf, sizeof(ipbuf));
                        printf(TCP_REPORT_TAG "DHCP done, IP=%s\r\n", ipbuf);
                        dhcp_ok = 1;
                    } else {
                        qurt_thread_sleep(2500);
                        netif_set_addr(nif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
                        dhcp_start(nif);
                        printf(TCP_REPORT_TAG "DHCP restarted on netif\r\n");
                        for (int w = 0; w < 75 && !dhcp_ok; w++) {
                            qurt_thread_sleep(100);
                            if (dhcp_supplied_address(nif)) {
                                char ipbuf[16];
                                ip4addr_ntoa_r(netif_ip4_addr(nif), ipbuf, sizeof(ipbuf));
                                printf(TCP_REPORT_TAG "DHCP done, IP=%s\r\n", ipbuf);
                                dhcp_ok = 1;
                            }
                        }
                        if (!dhcp_ok)
                            printf(TCP_REPORT_TAG "DHCP timeout after 10s\r\n");
                    }
                }
            }

            {
                char *pbuf = g_pending_result;
                int   rem  = (int)sizeof(g_pending_result);
                int   ppos = 0;
                for (int ri = 0; ri < loc_cnt && ppos < rem - 2; ri++) {
                    int n = snprintf(pbuf + ppos, rem - ppos,
                                     "%s%s", ri > 0 ? "\n" : "", loc_results[ri]);
                    if (n > 0) ppos += n;
                }
                pbuf[ppos] = '\0';
                g_pending_result_valid = (loc_cnt > 0) ? 1 : 0;
            }
            printf(TCP_REPORT_TAG "locate done: %d results pending\r\n", loc_cnt);

            nt_unassoc_ftm_clear_aps();
            g_tcp_ap_cnt = 0;
            #undef _DEV_
            #undef LOC_MAX_RESULTS
            return;

        } else if (strcmp(rx_buf, "rtt_ap_clear") == 0) {
            nt_unassoc_ftm_clear_aps();
            g_tcp_ap_cnt = 0;
            printf(TCP_REPORT_TAG "AP list cleared\r\n");
        }

        next_cmd:;
    }
}

static void tcp_task_fn(void *param)
{
    (void)param;

    while (!g_tcp_stop) {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) { qurt_thread_sleep(2000); continue; }

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(g_tcp_server_port);
        inet_pton(AF_INET, g_tcp_server_ip, &addr.sin_addr);

        int conn_errno = 0;
        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            conn_errno = errno;
            printf(TCP_REPORT_TAG "reconnect to %s:%d failed (errno=%d)\r\n",
                   g_tcp_server_ip, g_tcp_server_port, conn_errno);
            closesocket(sock);

#ifdef NT_DEV_STA_ID
            extern dev_common_t *gpDevCommon;
            devh_t *_dev = (gpDevCommon && gpDevCommon->devp[NT_DEV_STA_ID])
                           ? gpDevCommon->devp[NT_DEV_STA_ID] : NULL;
#else
            extern devh_t *gdevp;
            devh_t *_dev = gdevp;
#endif
            if (_dev && !CM_DEVICE_CONNECTED(_dev)) {
                printf(TCP_REPORT_TAG "WiFi down, reconnecting hotspot...\r\n");
                if (g_hotspot_ssid[0]) {
                    qapi_WLAN_Auth_Mode_e wpa2 = QAPI_WLAN_AUTH_WPA2_PSK_E;
                    qapi_WLAN_Crypt_Type_e aes  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                                        &wpa2, sizeof(wpa2), FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                        __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                                        &aes, sizeof(aes), FALSE);
                    if (g_hotspot_pass[0])
                        qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                                            g_hotspot_pass, strlen(g_hotspot_pass) + 1, FALSE);
                    uint8_t zero_bssid[6] = {0};
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BSSID,
                                        zero_bssid, 6, FALSE);
                    qapi_WLAN_Set_Param(RTT_WLAN_DEV_ID,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                                        g_hotspot_ssid, strlen(g_hotspot_ssid), FALSE);
                    qapi_WLAN_Commit(RTT_WLAN_DEV_ID);
                } else {
                    extern qapi_Status_t wmi_connect(void);
                    wmi_connect();
                }
                for (int w = 0; w < 100 && !g_tcp_stop; w++) {
                    if (CM_DEVICE_CONNECTED(_dev)) break;
                    qurt_thread_sleep(100);
                }
                if (CM_DEVICE_CONNECTED(_dev)) {
                    /* Wait for DHCP to assign IP, then reuse if GW matches cached server IP */
                    struct netif *nif = NULL;
                    NETIF_FOREACH(nif) { break; }
                    int ip_ready = 0;
                    for (int w = 0; w < 75 && !g_tcp_stop; w++) {
                        qurt_thread_sleep(100);
                        if (nif && dhcp_supplied_address(nif)) { ip_ready = 1; break; }
                    }
                    if (ip_ready && nif) {
                        ip4_addr_t gw = *netif_ip4_gw(nif);
                        char new_gw[40];
                        ip4addr_ntoa_r(&gw, new_gw, sizeof(new_gw));
                        if (strcmp(new_gw, g_tcp_server_ip) == 0) {
                            printf(TCP_REPORT_TAG "WiFi reconnected, GW unchanged=%s\r\n",
                                   g_tcp_server_ip);
                        } else {
                            memscpy(g_tcp_server_ip, sizeof(g_tcp_server_ip),
                                    new_gw, strlen(new_gw) + 1);
                            printf(TCP_REPORT_TAG "WiFi reconnected, GW changed to %s\r\n",
                                   g_tcp_server_ip);
                        }
                    } else {
                        printf(TCP_REPORT_TAG "WiFi reconnected but DHCP timeout, will retry\r\n");
                    }
                } else {
                    printf(TCP_REPORT_TAG "WiFi reconnect failed, will retry\r\n");
                }
            }

            /* EHOSTUNREACH(113): route not ready yet after DHCP, wait briefly */
            qurt_thread_sleep(conn_errno == 113 ? 300 : 200);
            continue;
        }
        printf(TCP_REPORT_TAG "connected to %s:%d\r\n",
               g_tcp_server_ip, g_tcp_server_port);
        g_tcp_sock = sock;

        struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        tcp_session(sock);
        closesocket(sock);
        g_tcp_sock = -1;
        printf(TCP_REPORT_TAG "session ended, will reconnect\r\n");

        qurt_thread_sleep(200);
    }

    g_tcp_task_handle = NULL;
    vTaskDelete(NULL);
}

static QCLI_Command_Status_t cmd_rtt_tcp_start(uint32_t Parameter_Count,
                                                QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 2) {
        printf("Usage: rtt_tcp_start <server_ip> <port> [ssid] [password]\r\n");
        printf("  e.g. rtt_tcp_start 192.168.43.1 8080 rttphone <password>\r\n");
        return QCLI_STATUS_USAGE_E;
    }

    if (g_tcp_task_handle != NULL) {
        printf(TCP_REPORT_TAG "already running, use rtt_tcp_stop first\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    const char *ip   = (const char *)Parameter_List[0].String_Value;
    uint16_t    port = (uint16_t)atoi((const char *)Parameter_List[1].String_Value);

    memscpy(g_tcp_server_ip, sizeof(g_tcp_server_ip), ip, strlen(ip) + 1);
    g_tcp_server_port = port;

    /* Optional hotspot SSID + password for reconnect after connected FTM */
    if (Parameter_Count >= 4) {
        strlcpy(g_hotspot_ssid, (const char *)Parameter_List[2].String_Value, sizeof(g_hotspot_ssid));
        strlcpy(g_hotspot_pass, (const char *)Parameter_List[3].String_Value, sizeof(g_hotspot_pass));
    } else if (Parameter_Count >= 3) {
        strlcpy(g_hotspot_ssid, (const char *)Parameter_List[2].String_Value, sizeof(g_hotspot_ssid));
        g_hotspot_pass[0] = '\0';
    } else {
        /* Auto-detect: read current connected SSID */
        uint32_t ssid_len = sizeof(g_hotspot_ssid) - 1;
        g_hotspot_ssid[0] = '\0';
        qapi_WLAN_Get_Param(RTT_WLAN_DEV_ID,
                            __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                            g_hotspot_ssid, &ssid_len);
        /* Also save password */
        uint32_t pass_len = sizeof(g_hotspot_pass) - 1;
        g_hotspot_pass[0] = '\0';
        qapi_WLAN_Get_Param(RTT_WLAN_DEV_ID,
                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                            g_hotspot_pass, &pass_len);
        printf(TCP_REPORT_TAG "auto hotspot ssid=%s\r\n", g_hotspot_ssid);
    }

    g_tcp_stop = 0;

    BaseType_t ret = nt_qurt_thread_create(tcp_task_fn, "rtt_tcp",
                                           WIFI_MNGR_TASK_STACK_SIZE * 4,
                                           NULL,
                                           7,
                                           &g_tcp_task_handle);
    if (ret != pdPASS) {
        printf(TCP_REPORT_TAG "failed to create task\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    printf(TCP_REPORT_TAG "TCP task started, connecting to %s:%d\r\n", ip, port);
    return QCLI_STATUS_SUCCESS_E;
}

static QCLI_Command_Status_t cmd_rtt_tcp_stop(uint32_t Parameter_Count,
                                               QCLI_Parameter_t *Parameter_List)
{
    (void)Parameter_Count; (void)Parameter_List;
    g_tcp_stop = 1;
    if (g_tcp_sock >= 0) closesocket(g_tcp_sock);
    nt_unassoc_ftm_clear_aps();
    g_tcp_task_handle = NULL;
    return QCLI_STATUS_SUCCESS_E;
}

/* ==========================================================================
 * NT_FN_RTT_AP_TEST — minimal "730 as SoftAP + TCP server" smoke test.
 * Default OFF: undefine unless explicitly enabled for a debug build.
 * Switches dev 0 to AP mode, sets SSID/password/channel, then runs a plain
 * TCP listen/accept loop that sends one fixed JSON line per connection.
 * Not wired into any FTM/positioning logic — pure connectivity check.
 *
 * Usage:  rtt_ap_test_start <ssid> <password|open> [channel] [port]
 *         rtt_ap_test_stop
 * ========================================================================== */
//#define NT_FN_RTT_AP_TEST

#ifdef NT_FN_RTT_AP_TEST

static volatile int g_ap_test_stop        = 0;
static TaskHandle_t g_ap_test_task_handle = NULL;
static int          g_ap_test_listen_sock = -1;
static uint16_t     g_ap_test_port        = 8080;

static void ap_test_task_fn(void *param)
{
    (void)param;

    int listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock < 0) {
        printf(TCP_REPORT_TAG "ap_test: socket() failed\r\n");
        g_ap_test_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(g_ap_test_port);

    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf(TCP_REPORT_TAG "ap_test: bind() failed on port %u\r\n", g_ap_test_port);
        closesocket(listen_sock);
        g_ap_test_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_sock, 2) < 0) {
        printf(TCP_REPORT_TAG "ap_test: listen() failed\r\n");
        closesocket(listen_sock);
        g_ap_test_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    g_ap_test_listen_sock = listen_sock;
    printf(TCP_REPORT_TAG "ap_test: listening on 0.0.0.0:%u\r\n", g_ap_test_port);

    while (!g_ap_test_stop) {
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(listen_sock, &rset);

        int sel = select(listen_sock + 1, &rset, NULL, NULL, &tv);
        if (sel <= 0) continue;

        struct sockaddr_in peer;
        uint32_t peer_len = sizeof(peer);
        int client_sock = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
        if (client_sock < 0) continue;

        printf(TCP_REPORT_TAG "ap_test: client connected\r\n");
        tcp_send_line(client_sock, "{\"type\":\"hello\",\"msg\":\"730 AP OK\"}");

        char rx_buf[128];
        struct timeval rx_tv = {.tv_sec = 3, .tv_usec = 0};
        setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &rx_tv, sizeof(rx_tv));
        while (!g_ap_test_stop) {
            int n = recv(client_sock, rx_buf, sizeof(rx_buf) - 1, 0);
            if (n <= 0) break;
            rx_buf[n] = '\0';
            printf(TCP_REPORT_TAG "ap_test: recv %d bytes: %s\r\n", n, rx_buf);
            tcp_send_line(client_sock, "{\"type\":\"echo\",\"msg\":\"ack\"}");
        }
        closesocket(client_sock);
        printf(TCP_REPORT_TAG "ap_test: client disconnected\r\n");
    }

    closesocket(listen_sock);
    g_ap_test_listen_sock = -1;
    g_ap_test_task_handle = NULL;
    vTaskDelete(NULL);
}

static QCLI_Command_Status_t cmd_rtt_ap_test_start(uint32_t Parameter_Count,
                                                    QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 2) {
        printf("Usage: rtt_ap_test_start <ssid> <password|open> [channel] [port]\r\n");
        printf("  e.g. rtt_ap_test_start rtt-730-ap mypassword 36 8080\r\n");
        return QCLI_STATUS_USAGE_E;
    }

    if (g_ap_test_task_handle != NULL) {
        printf(TCP_REPORT_TAG "ap_test: already running, use rtt_ap_test_stop first\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    const char *ssid     = (const char *)Parameter_List[0].String_Value;
    const char *password = (const char *)Parameter_List[1].String_Value;
    int channel = (Parameter_Count >= 3) ? atoi((char *)Parameter_List[2].String_Value) : 0;
    g_ap_test_port = (Parameter_Count >= 4) ? (uint16_t)atoi((char *)Parameter_List[3].String_Value) : 8080;

    qapi_WLAN_DEV_Mode_e ap_mode = DEV_MODE_AP_E;
    qapi_Status_t ret = qapi_WLAN_Set_Param(0,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                                            &ap_mode, sizeof(ap_mode), FALSE);
    if (ret != QAPI_OK) {
        printf(TCP_REPORT_TAG "ap_test: switch to AP mode failed (ret=%d)\r\n", ret);
        return QCLI_STATUS_ERROR_E;
    }

    /* See sap_demo_switch_to_ap(): the OPERATION_MODE switch kicks off async
     * DPM/WMI work that must finish before SSID/security params + Commit are
     * issued, otherwise qapi_WLAN_Commit() hangs. */
    qurt_thread_sleep(3000);

    if (strcmp(password, "open") == 0) {
        qapi_WLAN_Auth_Mode_e  auth_none  = QAPI_WLAN_AUTH_NONE_E;
        qapi_WLAN_Crypt_Type_e crypt_none = QAPI_WLAN_CRYPT_NONE_E;
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                            &auth_none, sizeof(auth_none), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                            &crypt_none, sizeof(crypt_none), FALSE);
    } else {
        qapi_WLAN_Auth_Mode_e  wpa2 = QAPI_WLAN_AUTH_WPA2_PSK_E;
        qapi_WLAN_Crypt_Type_e aes  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                            &wpa2, sizeof(wpa2), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                            &aes, sizeof(aes), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                            (void *)password, strlen(password), FALSE);
    }

    qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                        (void *)ssid, strlen(ssid), FALSE);

    if (channel > 0) {
        uint32_t chan_arr[2] = {(uint32_t)channel, 0};
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_CHANNEL,
                            chan_arr, sizeof(chan_arr), FALSE);
    }

    /* See sap_demo_switch_to_ap(): default DTIM period is too long for
     * phones in power-save mode and causes unicast frames (EAPOL, DHCP,
     * ...) to be dropped by the phone's own Wi-Fi firmware while waiting
     * for the AP to deliver them at the next DTIM beacon. */
    uint32_t dtim_period = 1;
    qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_AP_DTIM_INTERVAL,
                        &dtim_period, sizeof(dtim_period), FALSE);

    ret = qapi_WLAN_Commit(NT_DEV_AP_ID);
    if (ret != QAPI_OK) {
        printf(TCP_REPORT_TAG "ap_test: commit AP config failed (ret=%d)\r\n", ret);
        return QCLI_STATUS_ERROR_E;
    }
    printf(TCP_REPORT_TAG "ap_test: AP up, ssid=%s channel=%d\r\n", ssid, channel);

    /* Firmware AP mode does not auto-start a DHCP server -- without this,
     * clients associate but never get an IP (see sap_demo_switch_to_ap()
     * for the same pattern). */
    extern uint8_t nt_get_netifidx_by_devmode(uint8_t devid);
    qurt_thread_sleep(3000);
    struct netif *ap_test_nif = netif_get_by_index(nt_get_netifidx_by_devmode(AP_DEVICE));
    if (ap_test_nif) {
        ip4_addr_t ap_ip, ap_nm, ap_gw;
        IP4_ADDR(&ap_ip, 192, 168, 0, 1);
        IP4_ADDR(&ap_nm, 255, 255, 255, 0);
        IP4_ADDR(&ap_gw, 192, 168, 0, 1);
        netif_set_addr(ap_test_nif, &ap_ip, &ap_nm, &ap_gw);
        if (!nt_ap_dhcps_start(ap_test_nif)) {
            printf(TCP_REPORT_TAG "ap_test: DHCP server start failed\r\n");
        } else {
            printf(TCP_REPORT_TAG "ap_test: DHCP server start success\r\n");
        }
    } else {
        printf(TCP_REPORT_TAG "ap_test: no AP netif found for DHCP server\r\n");
    }

    g_ap_test_stop = 0;
    BaseType_t task_ret = nt_qurt_thread_create(ap_test_task_fn, "rtt_ap_test",
                                                WIFI_MNGR_TASK_STACK_SIZE * 4,
                                                NULL, 7, &g_ap_test_task_handle);
    if (task_ret != pdPASS) {
        printf(TCP_REPORT_TAG "ap_test: failed to create TCP server task\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    printf(TCP_REPORT_TAG "ap_test: TCP server task started on port %u\r\n", g_ap_test_port);
    return QCLI_STATUS_SUCCESS_E;
}

static QCLI_Command_Status_t cmd_rtt_ap_test_stop(uint32_t Parameter_Count,
                                                   QCLI_Parameter_t *Parameter_List)
{
    (void)Parameter_Count; (void)Parameter_List;
    g_ap_test_stop = 1;
    if (g_ap_test_listen_sock >= 0) closesocket(g_ap_test_listen_sock);
    g_ap_test_task_handle = NULL;
    printf(TCP_REPORT_TAG "ap_test: stopped (AP mode left as-is)\r\n");
    return QCLI_STATUS_SUCCESS_E;
}
#endif // NT_FN_RTT_AP_TEST

/* ==========================================================================
 * NT_FN_RTT_SAP_DEMO — "STA ranging <-> SoftAP push" loop demo.
 * Independent from NT_FN_RTT_AP_TEST: own static state, own task, own commands.
 *
 * Each cycle: unassoc FTM ranging (station mode) -> switch to SoftAP -> push
 * ftm_result JSON lines over TCP -> switch back to station -> sleep
 * interval_ms -> repeat.
 *
 * [batch]: number of ranging rounds to accumulate before switching to AP mode
 * and pushing them all at once, amortizing the AP/station switch cost (DPM
 * device add/del, DHCP restart) that makes SoftAP-mode ranging far noisier
 * than Server-mode. Default 1 preserves the original per-round behavior.
 *
 * Usage:  rtt_sap_demo_start <ap_idx_list> <cycles> <interval_ms> <ftms> <bw>
 *                             <ap_ssid> <ap_password|open> [channel] [port] [batch]
 *         rtt_sap_demo_stop
 * ========================================================================== */
#ifdef NT_FN_RTT_DEMO
#define NT_FN_RTT_SAP_DEMO
#endif

#ifdef NT_FN_RTT_SAP_DEMO

#define SAP_DEMO_MAX_APS      RTT_BENCH_MAX_APS
#define SAP_DEMO_BATCH_MAX    10
#define SAP_DEMO_MAX_RESULTS  (SAP_DEMO_MAX_APS * SAP_DEMO_BATCH_MAX)
#define SAP_DEMO_ACCEPT_TIMEOUT_SEC 40

static volatile int   g_sap_demo_stop        = 0;
static TaskHandle_t   g_sap_demo_task_handle = NULL;
static int            g_sap_demo_listen_sock = -1;
static uint16_t       g_sap_demo_port        = 8080;
static int            g_sap_demo_channel     = 36;
static char           g_sap_demo_ssid[33]    = {0};
static char           g_sap_demo_pass[64]    = {0};
static int            g_sap_demo_ap_indices[SAP_DEMO_MAX_APS];
/* SSID actually seen in the negotiate-phase scan for each confirmed idx
 * (parallel to g_sap_demo_ap_indices) -- the whitelist's own ssid field is
 * often blank/stale for some APs, so ftm_result must not fall back to it. */
static char           g_sap_demo_ap_ssids[SAP_DEMO_MAX_APS][33];
static int            g_sap_demo_ap_cnt      = 0;
static int            g_sap_demo_cycles      = 0;   /* 0 = run forever */
static uint32_t       g_sap_demo_interval_ms = 3000;
static uint8_t        g_sap_demo_ftms        = 5;
static uint8_t        g_sap_demo_bw          = 9;
static int             g_sap_demo_batch       = 1;   /* station rounds per AP-mode push */

/* Whitelist indices the negotiate phase is allowed to compare scan results
 * against (set by cmd_rtt_sap_demo_start's <ap_idx_list>; empty = all). */
static int            g_sap_demo_whitelist_range[SAP_DEMO_MAX_APS];
static int            g_sap_demo_whitelist_range_cnt = 0;
/* Was 60 - too tight against sap_demo_offer_candidates' AP-selection UI flow:
 * a reconnect+repush on timeout wipes the App's in-progress checkbox
 * selection (see MainViewModel SapCandidates handler), so a timeout firing
 * mid-selection just restarts the same race forever. 120s gives enough
 * margin to tap "全选"/"获取定位" before the connection gets recycled. */
#define SAP_DEMO_NEGOTIATE_RECV_TIMEOUT_SEC 120

/* How often sap_demo_idle_wait_command sends a 1-byte heartbeat while
 * waiting for a command. Must stay well under the App's own client-side
 * read timeout (RttRepository.READ_TIMEOUT_MS = 150s) so a user who just
 * hasn't tapped anything yet never trips the App's timeout and gets
 * reconnect-churned for no reason. */
#define SAP_DEMO_IDLE_HEARTBEAT_SEC 20

/* One whitelist-matched scan hit: whitelist index + the SSID actually
 * broadcast by that BSSID in this scan (not the whitelist's stored SSID). */
typedef struct {
    int  idx;
    char ssid[33];
} sap_demo_candidate_t;

/* Instruction the App can send while sap_demo_task_fn is parked in
 * SAP_DEMO_STATE_IDLE (device sitting in AP mode, not touching station). */
typedef enum {
    SAP_IDLE_CMD_NONE = 0,
    SAP_IDLE_CMD_LOCATE_ONCE,
    SAP_IDLE_CMD_RESCAN,
    SAP_IDLE_CMD_START_CYCLE,
    SAP_IDLE_CMD_STOP_CYCLE,
} sap_demo_idle_cmd_t;

/* Switch device 0 to SoftAP mode with the demo's ssid/password/channel,
 * commit, and bring up the DHCP server on the resulting AP netif. Mirrors
 * cmd_rtt_ap_test_start's config sequence but keeps its own static state. */
static int sap_demo_switch_to_ap(void)
{
    qapi_WLAN_DEV_Mode_e ap_mode = DEV_MODE_AP_E;
    qapi_Status_t ret = qapi_WLAN_Set_Param(0,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                                            &ap_mode, sizeof(ap_mode), FALSE);
    if (ret != QAPI_OK) {
        printf(TCP_REPORT_TAG "sap_demo: switch to AP mode failed (ret=%d)\r\n", ret);
        return -1;
    }

    /* Back-to-back automation with no gap hangs at qapi_WLAN_Commit() --
     * the mode-switch kicks off async DPM/WMI work that must finish first. */
    qurt_thread_sleep(3000);

    if (strcmp(g_sap_demo_pass, "open") == 0) {
        qapi_WLAN_Auth_Mode_e  auth_none  = QAPI_WLAN_AUTH_NONE_E;
        qapi_WLAN_Crypt_Type_e crypt_none = QAPI_WLAN_CRYPT_NONE_E;
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                            &auth_none, sizeof(auth_none), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                            &crypt_none, sizeof(crypt_none), FALSE);
    } else {
        qapi_WLAN_Auth_Mode_e  wpa2 = QAPI_WLAN_AUTH_WPA2_PSK_E;
        qapi_WLAN_Crypt_Type_e aes  = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
                            &wpa2, sizeof(wpa2), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                            &aes, sizeof(aes), FALSE);
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
                            g_sap_demo_pass, strlen(g_sap_demo_pass), FALSE);
    }

    qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                        g_sap_demo_ssid, strlen(g_sap_demo_ssid), FALSE);

    if (g_sap_demo_channel > 0) {
        uint32_t chan_arr[2] = {(uint32_t)g_sap_demo_channel, 0};
        qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_CHANNEL,
                            chan_arr, sizeof(chan_arr), FALSE);
    }

    /* Default DTIM period is too long for phones in power-save mode: the AP
     * buffers unicast frames until the next DTIM beacon and the phone's own
     * firmware gives up first. DTIM=1 delivers every beacon. */
    uint32_t dtim_period = 1;
    qapi_WLAN_Set_Param(NT_DEV_AP_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_AP_DTIM_INTERVAL,
                        &dtim_period, sizeof(dtim_period), FALSE);

    ret = qapi_WLAN_Commit(NT_DEV_AP_ID);
    if (ret != QAPI_OK) {
        printf(TCP_REPORT_TAG "sap_demo: commit AP config failed (ret=%d)\r\n", ret);
        return -1;
    }
    printf(TCP_REPORT_TAG "sap_demo: AP up, ssid=%s channel=%d\r\n", g_sap_demo_ssid, g_sap_demo_channel);

    /* Poll for the AP netif instead of a fixed sleep: nt_dpm_add_dev_to_stack()
     * creates it synchronously inside WMI command processing, so it is often
     * ready well before 3000ms; cap the wait at the old fixed value so worst
     * case behavior is unchanged. */
    extern uint8_t nt_get_netifidx_by_devmode(uint8_t devid);
    struct netif *nif = NULL;
    int netif_wait_ms = 0;
    while (netif_wait_ms < 3000) {
        nif = netif_get_by_index(nt_get_netifidx_by_devmode(AP_DEVICE));
        if (nif) {
            break;
        }
        qurt_thread_sleep(100);
        netif_wait_ms += 100;
    }
    printf(TCP_REPORT_TAG "sap_demo: AP netif poll done after %dms, nif=%p\r\n", netif_wait_ms, (void *)nif);
    if (nif) {
        ip4_addr_t ap_ip, ap_nm, ap_gw;
        IP4_ADDR(&ap_ip, 192, 168, 0, 1);
        IP4_ADDR(&ap_nm, 255, 255, 255, 0);
        IP4_ADDR(&ap_gw, 192, 168, 0, 1);
        netif_set_addr(nif, &ap_ip, &ap_nm, &ap_gw);
        printf(TCP_REPORT_TAG "sap_demo: AP netif addr set, starting DHCP server\r\n");
        if (!nt_ap_dhcps_start(nif)) {
            printf(TCP_REPORT_TAG "sap_demo: DHCP server start failed\r\n");
        } else {
            printf(TCP_REPORT_TAG "sap_demo: DHCP server start success\r\n");
            /* AP is up and DHCP is serving -- this is the point at which a
             * client can join the SoftAP SSID and expect to get an IP. */
            printf(TCP_REPORT_TAG "sap_demo: SAP ready, App may connect to SSID now\r\n");
        }
    } else {
        printf(TCP_REPORT_TAG "sap_demo: no AP netif found for DHCP server\r\n");
    }

    printf(TCP_REPORT_TAG "sap_demo: switch_to_ap returning\r\n");
    return 0;
}

/* Switch device 0 back to station mode. Deliberately does NOT reconnect to
 * any hotspot - unassoc FTM ranging works fully disconnected, and touching
 * the tcp_task_fn reconnect path here would risk colliding with it. */
static int sap_demo_switch_to_station(void)
{
    /* Tears down BSS/clients before the mode switch -- skipping this leaves
     * the device wedged on the next AP bring-up. */
    qapi_WLAN_Disconnect(NT_DEV_AP_ID);

    /* qapi_WLAN_Disconnect() is a no-op for the AP device unless the driver's
     * single global "connected" flag (really a STA-join flag) happens to be
     * set, so ifState can silently stay IF_UP across cycles. If the next
     * sap_demo_switch_to_ap() sets DTIM while ifState is still IF_UP, the WMI
     * layer's DEVICE_CONNECTED(dev) check silently drops it -- poll ifState
     * back to IF_DOWN here so the next cycle's DTIM setting actually lands. */
    extern dev_common_t *gpDevCommon;
    if (gpDevCommon && gpDevCommon->devp[NT_DEV_AP_ID]) {
        devh_t *ap_dev = gpDevCommon->devp[NT_DEV_AP_ID];
        int wait_ms = 0;
        while (ap_dev->ifState != IF_DOWN && wait_ms < 3000) {
            qurt_thread_sleep(100);
            wait_ms += 100;
        }
        if (ap_dev->ifState != IF_DOWN) {
            printf(TCP_REPORT_TAG "sap_demo: WARNING ap ifState still %d after %dms wait, next DTIM set may be dropped\r\n",
                   ap_dev->ifState, wait_ms);
        }
    }

    qapi_WLAN_DEV_Mode_e sta_mode = DEV_MODE_STATION_E;
    qapi_Status_t ret = qapi_WLAN_Set_Param(0,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                                            &sta_mode, sizeof(sta_mode), FALSE);
    if (ret != QAPI_OK) {
        printf(TCP_REPORT_TAG "sap_demo: switch to station mode failed (ret=%d)\r\n", ret);
        return -1;
    }
    printf(TCP_REPORT_TAG "sap_demo: back to station mode\r\n");
    return 0;
}

/* Range every configured AP once (station mode, unassoc FTM, no connect
 * needed) and append one ftm_result JSON line per AP into results[].
 * Returns the number of lines written. Mirrors cmd_rtt_bench's per-AP loop
 * (qcli_demo_main.c cmd_rtt_bench) but writes JSON instead of stats.
 * batch_seq/batch_size are stamped into each JSON line so the App can tell
 * apart individual rounds within a batched push and replay them at the
 * original per-round pace instead of applying all of them at once. */
#define SAP_DEMO_RESULT_LINE_LEN 320

static int sap_demo_do_ranging_round(char results[][SAP_DEMO_RESULT_LINE_LEN], int max_results,
                                      int batch_seq, int batch_size)
{
    if (!g_tcp_ap_sem) g_tcp_ap_sem = xSemaphoreCreateBinary();

#ifdef NT_DEV_STA_ID
    extern dev_common_t *gpDevCommon;
    devh_t *dev = (gpDevCommon && gpDevCommon->devp[NT_DEV_STA_ID])
                  ? gpDevCommon->devp[NT_DEV_STA_ID] : NULL;
#else
    extern devh_t *gdevp;
    devh_t *dev = gdevp;
#endif
    if (!dev) {
        printf(TCP_REPORT_TAG "sap_demo: device not available for ranging\r\n");
        return 0;
    }

    int cnt = 0;
    for (int ai = 0; ai < g_sap_demo_ap_cnt && cnt < max_results; ai++) {
        const ap_whitelist_entry_t *wl = &g_ap_whitelist[g_sap_demo_ap_indices[ai]];
        uint8_t  use_bw = g_sap_demo_bw ? g_sap_demo_bw : (wl->forced_bw ? wl->forced_bw : 4);
        uint32_t saved_offset = g_ap_offset;
        if (wl->ap_offset_ps) g_ap_offset = wl->ap_offset_ps;

        unassoc_ftm_force_clear_aps();
        nt_unassoc_ftm_add_ap(wl->bssid, g_sap_demo_channel, 0.0f, 0.0f);

        xSemaphoreTake(g_tcp_ap_sem, 0);
        g_tcp_ap_dist_mm   = -1;
        g_tcp_ap_status    = 1;
        g_tcp_ap_expect_cb = 1;
        int rc = nt_unassoc_ftm_start(dev, g_sap_demo_ftms, use_bw, _tcp_range_ap_done_cb, NULL);
        if (rc != 0) {
            qurt_thread_sleep(500);
            rc = nt_unassoc_ftm_start(dev, g_sap_demo_ftms, use_bw, _tcp_range_ap_done_cb, NULL);
            if (rc != 0) g_tcp_ap_expect_cb = 0;
        }
        if (rc == 0)
            xSemaphoreTake(g_tcp_ap_sem, pdMS_TO_TICKS(UNASSOC_FTM_SESSION_TIMEOUT_MS + 2000));
        g_tcp_ap_expect_cb = 0;
        g_ap_offset = saved_offset;

        int32_t dist; int st;
        const unassoc_ftm_ap_entry_t *uap = nt_unassoc_ftm_get_ap(0);
        if (uap && uap->measured) {
            dist = ap_whitelist_apply_cal(wl, (int32_t)(int64_t)uap->distance_mm);
            st   = 0;
        } else {
            dist = -1;
            st   = 1;
        }
        const unassoc_ftm_bssid_history_t *hist = nt_unassoc_ftm_get_history(wl->bssid);
        int32_t smoothed_dist = dist;
        int     low_conf      = 0;
        if (hist && st == 0) {
            smoothed_dist = ap_whitelist_apply_cal(wl, (int32_t)hist->smoothed_distance_mm);
            low_conf      = hist->low_confidence;
        }
        printf(TCP_REPORT_TAG "sap_demo: ap_idx=%d dist=%d mm status=%d batch_seq=%d/%d smoothed_mm=%d low_conf=%d\r\n",
               g_sap_demo_ap_indices[ai], dist, st, batch_seq, batch_size, smoothed_dist, low_conf);

        const char *report_ssid = g_sap_demo_ap_ssids[ai][0] ? g_sap_demo_ap_ssids[ai] : wl->ssid;
        snprintf(results[cnt], SAP_DEMO_RESULT_LINE_LEN,
                 "{\"type\":\"ftm_result\",\"status\":%d,"
                 "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                 "\"ssid\":\"%s\",\"distance_mm\":%d,"
                 "\"distance_std_dev_mm\":0,\"rssi\":0,"
                 "\"num_attempted_measurements\":%d,"
                 "\"num_successful_measurements\":%d,"
                 "\"ranging_timestamp_ms\":%u,"
                 "\"batch_seq\":%d,\"batch_size\":%d}",
                 st,
                 wl->bssid[0], wl->bssid[1], wl->bssid[2],
                 wl->bssid[3], wl->bssid[4], wl->bssid[5],
                 /* push the K*MAD round-filtered distance instead of the raw
                  * reading, so the App sees the same de-outliered value that
                  * gets logged locally (smoothed_dist == dist when the round
                  * filter has no window yet or the sample wasn't flagged). */
                 report_ssid, smoothed_dist,
                 (int)g_sap_demo_ftms, st == 0 ? (int)g_sap_demo_ftms : 0,
                 (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS),
                 batch_seq, batch_size);
        cnt++;
        qurt_thread_sleep(500);
    }
    nt_unassoc_ftm_clear_aps();
    return cnt;
}

/* Accept one client on g_sap_demo_listen_sock (with timeout) and push all
 * result lines to it, then close. Returns 1 if a client was served, 0
 * otherwise; if the client sent "sap_stop_cycle" during the post-push drain,
 * *out_cmd is set so SAP_DEMO_STATE_CYCLE can break out instead of looping
 * forever (the App has no other way to interrupt a running cycle). */
static int sap_demo_push_results(int listen_sock, char results[][SAP_DEMO_RESULT_LINE_LEN], int result_cnt,
                                  sap_demo_idle_cmd_t *out_cmd)
{
    if (out_cmd) *out_cmd = SAP_IDLE_CMD_NONE;
    struct timeval tv = {.tv_sec = SAP_DEMO_ACCEPT_TIMEOUT_SEC, .tv_usec = 0};
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(listen_sock, &rset);

    int sel = select(listen_sock + 1, &rset, NULL, NULL, &tv);
    if (sel <= 0) {
        printf(TCP_REPORT_TAG "sap_demo: no client connected within %ds, skip push\r\n",
               SAP_DEMO_ACCEPT_TIMEOUT_SEC);
        return 0;
    }

    struct sockaddr_in peer;
    uint32_t peer_len = sizeof(peer);
    int client_sock = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
    if (client_sock < 0) return 0;

    printf(TCP_REPORT_TAG "sap_demo: client connected, pushing %d result(s)\r\n", result_cnt);
    for (int i = 0; i < result_cnt; i++) {
        if (tcp_send_line(client_sock, results[i]) != 0) {
            printf(TCP_REPORT_TAG "sap_demo: send stuck/failed, abandoning this push\r\n");
            closesocket(client_sock);
            return 0;
        }
    }
    /* send() only queues data locally; the caller deauths right after this
     * returns, so without waiting for the peer's FIN the data can be lost
     * mid-transmission ("Software caused connection abort" on the phone). */
    printf(TCP_REPORT_TAG "sap_demo: calling shutdown(SHUT_WR)\r\n");
    shutdown(client_sock, SHUT_WR);
    printf(TCP_REPORT_TAG "sap_demo: shutdown() returned, entering drain\r\n");
    {
        /* SO_RCVTIMEO on this lwIP stack is opportunistic, not a hard
         * deadline (observed hanging 12+ minutes despite a 2s timeout).
         * select() with a wall-clock deadline guarantees bounded exit.
         *
         * This drain exists so the local send buffer is flushed before the
         * caller deauths the client, not to wait for the peer's FIN (the
         * phone app was observed to almost never close its side after
         * receiving SHUT_WR, so a long deadline here is nearly always a
         * full timeout, not an early exit). 800ms is a generous margin for
         * a few hundred bytes of JSON to clear a local AP link.
         *
         * The App's only way to interrupt an ongoing CYCLE is to send
         * "sap_stop_cycle" into this same drain window (there is no other
         * command channel while the device is mid-cycle), so bytes received
         * here are checked against that one command instead of being
         * unconditionally discarded. */
        static char rx_buf[32];
        int rx_len = 0;
        int n = 0;
        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(800);
        while ((int32_t)(deadline - xTaskGetTickCount()) > 0) {
            fd_set drset;
            FD_ZERO(&drset);
            FD_SET(client_sock, &drset);
            struct timeval sel_tv = {.tv_sec = 0, .tv_usec = 100000};
            int dsel = select(client_sock + 1, &drset, NULL, NULL, &sel_tv);
            if (dsel <= 0) continue;
            char drain[32];
            n = recv(client_sock, drain, sizeof(drain), 0);
            if (n <= 0) break;
            if (out_cmd && rx_len < (int)sizeof(rx_buf) - 1) {
                int copy = n;
                if (copy > (int)sizeof(rx_buf) - 1 - rx_len) copy = (int)sizeof(rx_buf) - 1 - rx_len;
                memcpy(rx_buf + rx_len, drain, copy);
                rx_len += copy;
                rx_buf[rx_len] = 0;
                if (strstr(rx_buf, "sap_stop_cycle") != NULL) {
                    printf(TCP_REPORT_TAG "sap_demo: stop-cycle requested during drain\r\n");
                    *out_cmd = SAP_IDLE_CMD_STOP_CYCLE;
                }
            }
        }
        printf(TCP_REPORT_TAG "sap_demo: drain loop exited (last recv=%d)\r\n", n);
    }
    printf(TCP_REPORT_TAG "sap_demo: calling closesocket\r\n");
    closesocket(client_sock);
    printf(TCP_REPORT_TAG "sap_demo: push done, client closed\r\n");
    return 1;
}

/* Scan (station mode) and keep only BSSIDs that hit g_ap_whitelist and, if
 * g_sap_demo_whitelist_range_cnt > 0, whose whitelist index is also in that
 * range. Writes matched whitelist indices + the SSID actually seen in this
 * scan (not the whitelist's stored SSID, which may be blank or stale for
 * BSSID-matched entries) into out[]. Returns count. */
static int sap_demo_scan_candidates(sap_demo_candidate_t *out, int max_out)
{
    qapi_WLAN_Scan_Comp_Evt_t hdr = {0};
    int16_t bss_cnt = 0;

    printf(TCP_REPORT_TAG "sap_demo: scanning for whitelist candidates...\r\n");
    qapi_WLAN_Start_Scan(RTT_WLAN_DEV_ID, NULL);
    qapi_WLAN_Get_Scan_Results(RTT_WLAN_DEV_ID, &hdr, &bss_cnt);
    bss_cnt = hdr.num_bss_cur;
    if (bss_cnt <= 0) return 0;

    qapi_WLAN_Scan_Comp_Evt_t *evt = malloc(
        sizeof(qapi_WLAN_Scan_Comp_Evt_t) +
        bss_cnt * sizeof(qapi_WLAN_BSS_Scan_Info_t));
    if (!evt) return 0;
    qapi_WLAN_Get_Scan_Results(RTT_WLAN_DEV_ID, evt, &bss_cnt);

    int cnt = 0;
    for (int i = 0; i < bss_cnt && cnt < max_out; i++) {
        qapi_WLAN_BSS_Scan_Info_t *bss = &evt->scan_bss_info[i];
        const ap_whitelist_entry_t *wl = ap_whitelist_lookup(bss->bssid);
        if (!wl) continue;
        int idx = (int)(wl - g_ap_whitelist);
        if (g_sap_demo_whitelist_range_cnt > 0) {
            int in_range = 0;
            for (int r = 0; r < g_sap_demo_whitelist_range_cnt; r++)
                if (g_sap_demo_whitelist_range[r] == idx) { in_range = 1; break; }
            if (!in_range) continue;
        }
        int dup = 0;
        for (int c = 0; c < cnt; c++) if (out[c].idx == idx) { dup = 1; break; }
        if (dup) continue;
        out[cnt].idx = idx;
        int slen = bss->ssid_Length < 32 ? bss->ssid_Length : 32;
        memset(out[cnt].ssid, 0, sizeof(out[cnt].ssid));
        memscpy(out[cnt].ssid, sizeof(out[cnt].ssid), bss->ssid, slen);
        cnt++;
    }
    free(evt);
    printf(TCP_REPORT_TAG "sap_demo: scan found %d whitelist candidate(s)\r\n", cnt);
    return cnt;
}

/* Push the candidate list to the App and wait for it to either request a
 * rescan ("sap_rescan") or confirm a subset ({"cmd":"sap_confirm","idx":[..]}).
 * On confirm, fills g_sap_demo_ap_indices/g_sap_demo_ap_cnt and returns 1.
 * On explicit rescan request, returns -1 (caller should tear down AP and
 * rescan). On accept timeout / recv timeout / client disconnect without a
 * decision, returns 0 (caller should keep the AP up and just re-listen -
 * the candidate list didn't change, so there's no reason to cycle STA/AP). */
static int sap_demo_offer_candidates(int listen_sock, const sap_demo_candidate_t *cand, int cand_cnt)
{
    struct timeval tv = {.tv_sec = SAP_DEMO_ACCEPT_TIMEOUT_SEC, .tv_usec = 0};
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(listen_sock, &rset);
    int sel = select(listen_sock + 1, &rset, NULL, NULL, &tv);
    if (sel <= 0) {
        printf(TCP_REPORT_TAG "sap_demo: no client connected within %ds, keep AP up and re-listen\r\n",
               SAP_DEMO_ACCEPT_TIMEOUT_SEC);
        return 0;
    }

    struct sockaddr_in peer;
    uint32_t peer_len = sizeof(peer);
    int client_sock = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
    if (client_sock < 0) return 0;

    int json_sz = 64 + cand_cnt * 96;
    char *line = malloc(json_sz);
    if (!line) { closesocket(client_sock); return 0; }
    int pos = 0;
    pos += snprintf(line + pos, json_sz - pos, "{\"type\":\"sap_candidates\",\"aps\":[");
    for (int i = 0; i < cand_cnt; i++) {
        const ap_whitelist_entry_t *wl = &g_ap_whitelist[cand[i].idx];
        pos += snprintf(line + pos, json_sz - pos,
                        "%s{\"idx\":%d,\"ssid\":\"%s\","
                        "\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                        "\"channel\":%d,\"rssi\":0}",
                        i > 0 ? "," : "", cand[i].idx, cand[i].ssid,
                        wl->bssid[0], wl->bssid[1], wl->bssid[2],
                        wl->bssid[3], wl->bssid[4], wl->bssid[5],
                        g_sap_demo_channel);
    }
    snprintf(line + pos, json_sz - pos, "]}");
    int send_ret = tcp_send_line(client_sock, line);
    free(line);
    if (send_ret != 0) {
        printf(TCP_REPORT_TAG "sap_demo: send stuck/failed while offering candidates, abandoning\r\n");
        closesocket(client_sock);
        return 0;
    }
    printf(TCP_REPORT_TAG "sap_demo: pushed %d candidate(s), waiting for App decision\r\n", cand_cnt);

    /* SO_RCVTIMEO on this lwIP stack is opportunistic, not a hard deadline
     * (see sap_demo_push_results' drain loop comment - observed hanging
     * 12+ minutes despite a short timeout). select() with a wall-clock
     * deadline guarantees this negotiate wait can't hang past its budget. */
    TickType_t negotiate_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(SAP_DEMO_NEGOTIATE_RECV_TIMEOUT_SEC * 1000);

    static char rx_buf[512];
    int confirmed = 0;
    while (!g_sap_demo_stop) {
        memset(rx_buf, 0, sizeof(rx_buf));
        int total = 0;
        int broken = 0;
        while (total < (int)sizeof(rx_buf) - 1) {
            if ((int32_t)(negotiate_deadline - xTaskGetTickCount()) <= 0) { broken = 1; break; }
            fd_set rrset;
            FD_ZERO(&rrset);
            FD_SET(client_sock, &rrset);
            struct timeval sel_tv = {.tv_sec = 0, .tv_usec = 200000};
            int rsel = select(client_sock + 1, &rrset, NULL, NULL, &sel_tv);
            if (rsel <= 0) continue;
            int n = recv(client_sock, rx_buf + total, 1, 0);
            if (n == 0) { broken = 1; break; }
            if (n < 0) { broken = 1; break; }
            if (rx_buf[total] == '\n') { rx_buf[total] = 0; break; }
            total++;
        }
        if (broken) break;
        if (!rx_buf[0]) continue;
        printf(TCP_REPORT_TAG "sap_demo: negotiate recv: %s\r\n", rx_buf);

        if (strcmp(rx_buf, "sap_rescan") == 0) {
            confirmed = -1; /* explicit rescan request -> caller tears down AP */
            break;
        } else if (strstr(rx_buf, "\"sap_confirm\"") != NULL) {
            int idx_list[SAP_DEMO_MAX_APS];
            int idx_cnt = 0;
            const char *p = strstr(rx_buf, "\"idx\":[");
            if (p) {
                p += 7;
                while (*p && *p != ']' && idx_cnt < SAP_DEMO_MAX_APS) {
                    idx_list[idx_cnt++] = atoi(p);
                    while (*p && *p != ',' && *p != ']') p++;
                    if (*p == ',') p++;
                }
            }
            if (idx_cnt > 0) {
                g_sap_demo_ap_cnt = idx_cnt;
                memscpy(g_sap_demo_ap_indices, sizeof(g_sap_demo_ap_indices),
                        idx_list, idx_cnt * sizeof(int));
                for (int k = 0; k < idx_cnt; k++) {
                    g_sap_demo_ap_ssids[k][0] = '\0';
                    for (int c = 0; c < cand_cnt; c++) {
                        if (cand[c].idx == idx_list[k]) {
                            memscpy(g_sap_demo_ap_ssids[k], sizeof(g_sap_demo_ap_ssids[k]),
                                    cand[c].ssid, sizeof(cand[c].ssid));
                            break;
                        }
                    }
                }
                confirmed = 1;
            }
            break;
        }
    }

    shutdown(client_sock, SHUT_WR);
    closesocket(client_sock);
    return confirmed;
}

/* Runs before the ranging loop starts: scan+whitelist match -> bring up
 * SoftAP -> push candidate list -> wait for App to confirm (or rescan).
 * Stays in AP mode across repeated accept-timeouts / unconfirmed clients -
 * the candidate list doesn't change between attempts, so there's no reason
 * to tear the AP down and go rescan in station mode unless the App itself
 * asks for "sap_rescan". Leaves the device in station mode when it returns
 * 1 (confirmed), ready for the ranging loop. */
static int sap_demo_negotiate_ap_list(void)
{
    while (!g_sap_demo_stop) {
        sap_demo_candidate_t cand[SAP_DEMO_MAX_APS];
        int cand_cnt = sap_demo_scan_candidates(cand, SAP_DEMO_MAX_APS);

        if (sap_demo_switch_to_ap() != 0) {
            qurt_thread_sleep(g_sap_demo_interval_ms);
            continue;
        }

        int listen_sock = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_sock < 0) {
            sap_demo_switch_to_station();
            qurt_thread_sleep(g_sap_demo_interval_ms);
            continue;
        }
        {
            int reuse = 1;
            setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port        = htons(g_sap_demo_port);
        int bind_ret = bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr));
        int listen_ret = (bind_ret == 0) ? listen(listen_sock, 2) : -1;

        if (bind_ret != 0 || listen_ret != 0) {
            printf(TCP_REPORT_TAG "sap_demo: negotiate bind/listen failed on port %u\r\n", g_sap_demo_port);
            closesocket(listen_sock);
            sap_demo_switch_to_station();
            qurt_thread_sleep(g_sap_demo_interval_ms);
            continue;
        }

        g_sap_demo_listen_sock = listen_sock;
        int confirmed = 0;
        while (!g_sap_demo_stop) {
            confirmed = sap_demo_offer_candidates(listen_sock, cand, cand_cnt);
            if (confirmed != 0) break; /* 1 = confirmed, -1 = explicit rescan */
        }
        g_sap_demo_listen_sock = -1;
        closesocket(listen_sock);

        sap_demo_switch_to_station();

        if (confirmed == 1) return 1;
        if (g_sap_demo_stop) return 0;
        printf(TCP_REPORT_TAG "sap_demo: negotiate rescan requested, rescanning...\r\n");
    }
    return 0;
}

/* Bring up AP mode and push result lines to the first client that connects
 * within SAP_DEMO_ACCEPT_TIMEOUT_SEC (or skip the push on timeout/bind
 * failure). Device is left in AP mode either way; caller decides what to do
 * next (park in AP mode, or switch back to station for another round).
 * Returns SAP_IDLE_CMD_STOP_CYCLE if the client asked to stop during the
 * push's drain window, SAP_IDLE_CMD_NONE otherwise. */
static sap_demo_idle_cmd_t sap_demo_switch_ap_and_push(char results[][SAP_DEMO_RESULT_LINE_LEN], int result_cnt)
{
    if (sap_demo_switch_to_ap() != 0) return SAP_IDLE_CMD_NONE;

    printf(TCP_REPORT_TAG "sap_demo: opening listen socket\r\n");
    int listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    printf(TCP_REPORT_TAG "sap_demo: socket() = %d\r\n", listen_sock);
    if (listen_sock < 0) {
        printf(TCP_REPORT_TAG "sap_demo: socket() failed\r\n");
        return SAP_IDLE_CMD_NONE;
    }
    /* Without this, a prior socket lingering in TIME_WAIT on this port makes
     * bind() fail on subsequent rounds. */
    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(g_sap_demo_port);

    int bind_ret = bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr));
    printf(TCP_REPORT_TAG "sap_demo: bind() = %d\r\n", bind_ret);
    int listen_ret = (bind_ret == 0) ? listen(listen_sock, 2) : -1;
    printf(TCP_REPORT_TAG "sap_demo: listen() = %d\r\n", listen_ret);
    sap_demo_idle_cmd_t cmd = SAP_IDLE_CMD_NONE;
    if (bind_ret == 0 && listen_ret == 0) {
        g_sap_demo_listen_sock = listen_sock;
        sap_demo_push_results(listen_sock, results, result_cnt, &cmd);
    } else {
        printf(TCP_REPORT_TAG "sap_demo: bind/listen failed on port %u\r\n", g_sap_demo_port);
    }
    g_sap_demo_listen_sock = -1;
    closesocket(listen_sock);
    printf(TCP_REPORT_TAG "sap_demo: listen socket closed\r\n");
    return cmd;
}

/* Parked in AP mode waiting for the App to ask for something (device does
 * NOT touch station mode until a command arrives -- that's the whole point:
 * the App controls exactly when the radio disrupts its AP link). Opens a
 * listen socket, accepts one client, and waits indefinitely (no overall
 * deadline -- see SAP_DEMO_IDLE_HEARTBEAT_SEC) for a single command line.
 * Returns the parsed command; SAP_IDLE_CMD_NONE on accept timeout,
 * disconnect, or g_sap_demo_stop -- caller just loops back into idle in
 * that case. */
static sap_demo_idle_cmd_t sap_demo_idle_wait_command(void)
{
    int listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock < 0) return SAP_IDLE_CMD_NONE;
    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(g_sap_demo_port);
    int bind_ret = bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr));
    int listen_ret = (bind_ret == 0) ? listen(listen_sock, 2) : -1;
    if (bind_ret != 0 || listen_ret != 0) {
        printf(TCP_REPORT_TAG "sap_demo: idle bind/listen failed on port %u\r\n", g_sap_demo_port);
        closesocket(listen_sock);
        return SAP_IDLE_CMD_NONE;
    }
    g_sap_demo_listen_sock = listen_sock;

    struct timeval tv = {.tv_sec = SAP_DEMO_ACCEPT_TIMEOUT_SEC, .tv_usec = 0};
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(listen_sock, &rset);
    int sel = select(listen_sock + 1, &rset, NULL, NULL, &tv);
    if (sel <= 0) {
        g_sap_demo_listen_sock = -1;
        closesocket(listen_sock);
        return SAP_IDLE_CMD_NONE;
    }
    struct sockaddr_in peer;
    uint32_t peer_len = sizeof(peer);
    int client_sock = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
    g_sap_demo_listen_sock = -1;
    closesocket(listen_sock);
    if (client_sock < 0) return SAP_IDLE_CMD_NONE;

    /* No SO_RCVTIMEO here -- it's opportunistic on this lwIP stack, not a
     * hard deadline (see sap_demo_push_results' drain loop comment --
     * observed hanging 12+ minutes despite a short timeout). select() with
     * a bounded per-tick wait guarantees this loop can always notice
     * g_sap_demo_stop and a dead peer. The user may sit on this screen for
     * a long time without tapping anything, so there's no overall give-up
     * deadline here (unlike the negotiate wait) -- as long as the
     * connection is genuinely alive we keep waiting for a real command,
     * and prove liveness to the App with a periodic 1-byte heartbeat so
     * its own client-side read timeout never fires while just idling. */
    static char rx_buf[512];
    sap_demo_idle_cmd_t cmd = SAP_IDLE_CMD_NONE;
    while (!g_sap_demo_stop) {
        memset(rx_buf, 0, sizeof(rx_buf));
        int total = 0;
        int broken = 0;
        while (total < (int)sizeof(rx_buf) - 1) {
            fd_set rrset;
            FD_ZERO(&rrset);
            FD_SET(client_sock, &rrset);
            struct timeval sel_tv = {.tv_sec = SAP_DEMO_IDLE_HEARTBEAT_SEC, .tv_usec = 0};
            int rsel = select(client_sock + 1, &rrset, NULL, NULL, &sel_tv);
            if (rsel == 0) {
                if (send(client_sock, "\n", 1, 0) <= 0) { broken = 1; break; }
                continue;
            }
            if (rsel < 0) { broken = 1; break; }
            int n = recv(client_sock, rx_buf + total, 1, 0);
            if (n <= 0) { broken = 1; break; }
            if (rx_buf[total] == '\n') { rx_buf[total] = 0; break; }
            total++;
        }
        if (broken) break;
        if (!rx_buf[0]) continue;
        printf(TCP_REPORT_TAG "sap_demo: idle recv: %s\r\n", rx_buf);

        if (strcmp(rx_buf, "sap_locate_once") == 0) {
            cmd = SAP_IDLE_CMD_LOCATE_ONCE;
            break;
        } else if (strcmp(rx_buf, "sap_rescan") == 0) {
            cmd = SAP_IDLE_CMD_RESCAN;
            break;
        } else if (strcmp(rx_buf, "sap_start_cycle") == 0) {
            cmd = SAP_IDLE_CMD_START_CYCLE;
            break;
        }
    }

    shutdown(client_sock, SHUT_WR);
    closesocket(client_sock);
    return cmd;
}

typedef enum {
    SAP_DEMO_STATE_NEGOTIATE,
    SAP_DEMO_STATE_IDLE,
    SAP_DEMO_STATE_CYCLE,
    SAP_DEMO_STATE_EXIT,
} sap_demo_state_t;

static void sap_demo_task_fn(void *param)
{
    (void)param;

    static char results[SAP_DEMO_MAX_RESULTS][SAP_DEMO_RESULT_LINE_LEN];
    int cycle = 0;
    sap_demo_state_t state = SAP_DEMO_STATE_NEGOTIATE;

    while (state != SAP_DEMO_STATE_EXIT) {
        switch (state) {
        case SAP_DEMO_STATE_NEGOTIATE:
            printf(TCP_REPORT_TAG "sap_demo: negotiating AP list with App before ranging starts\r\n");
            if (!sap_demo_negotiate_ap_list()) {
                printf(TCP_REPORT_TAG "sap_demo: negotiate aborted (stop requested), task exiting\r\n");
                state = SAP_DEMO_STATE_EXIT;
                break;
            }
            /* negotiate leaves the device in station mode; IDLE parks in AP
             * mode instead, so switch once here before entering the wait. */
            if (sap_demo_switch_to_ap() != 0) {
                qurt_thread_sleep(g_sap_demo_interval_ms);
                state = SAP_DEMO_STATE_NEGOTIATE;
                break;
            }
            printf(TCP_REPORT_TAG "sap_demo: AP list confirmed (%d AP(s)), parked in AP mode awaiting App command\r\n",
                   g_sap_demo_ap_cnt);
            state = SAP_DEMO_STATE_IDLE;
            break;

        case SAP_DEMO_STATE_IDLE: {
            if (g_sap_demo_stop) { state = SAP_DEMO_STATE_EXIT; break; }
            sap_demo_idle_cmd_t cmd = sap_demo_idle_wait_command();
            if (g_sap_demo_stop) { state = SAP_DEMO_STATE_EXIT; break; }
            switch (cmd) {
            case SAP_IDLE_CMD_LOCATE_ONCE:
                printf(TCP_REPORT_TAG "sap_demo: locate-once requested\r\n");
                sap_demo_switch_to_station();
                {
                    int result_cnt = sap_demo_do_ranging_round(results, SAP_DEMO_MAX_RESULTS, 0, 1);
                    sap_demo_switch_ap_and_push(results, result_cnt);
                }
                state = SAP_DEMO_STATE_IDLE; /* stay parked in AP mode */
                break;
            case SAP_IDLE_CMD_RESCAN:
                printf(TCP_REPORT_TAG "sap_demo: rescan requested from idle\r\n");
                sap_demo_switch_to_station();
                state = SAP_DEMO_STATE_NEGOTIATE;
                break;
            case SAP_IDLE_CMD_START_CYCLE:
                printf(TCP_REPORT_TAG "sap_demo: start-cycle requested, entering autonomous loop\r\n");
                sap_demo_switch_to_station();
                cycle = 0;
                state = SAP_DEMO_STATE_CYCLE;
                break;
            case SAP_IDLE_CMD_NONE:
            default:
                state = SAP_DEMO_STATE_IDLE; /* timeout/disconnect, keep waiting */
                break;
            }
            break;
        }

        case SAP_DEMO_STATE_CYCLE:
            if (g_sap_demo_stop || (g_sap_demo_cycles > 0 && cycle >= g_sap_demo_cycles)) {
                state = SAP_DEMO_STATE_EXIT;
                break;
            }
            cycle++;
            printf(TCP_REPORT_TAG "sap_demo: cycle %d start (station ranging, batch=%d)\r\n",
                   cycle, g_sap_demo_batch);
            {
                int result_cnt = 0;
                for (int b = 0; b < g_sap_demo_batch && !g_sap_demo_stop; b++) {
                    result_cnt += sap_demo_do_ranging_round(&results[result_cnt],
                                                              SAP_DEMO_MAX_RESULTS - result_cnt,
                                                              b, g_sap_demo_batch);
                    if (b < g_sap_demo_batch - 1 && !g_sap_demo_stop)
                        qurt_thread_sleep(g_sap_demo_interval_ms);
                }

                if (g_sap_demo_stop) { state = SAP_DEMO_STATE_EXIT; break; }

                /* unassoc FTM ranging leaves HAL/RXP filter state dirty; switching
                 * straight to AP mode collides with ap_start_bss and hangs the
                 * device. A fixed delay does not fix this -- only re-driving the
                 * operation-mode state machine does, which this explicit
                 * station-mode set achieves (a full WLAN disable/enable cycle
                 * also works but corrupts the heap when repeated). */
                sap_demo_switch_to_station();
                sap_demo_idle_cmd_t push_cmd = sap_demo_switch_ap_and_push(results, result_cnt);

                printf(TCP_REPORT_TAG "sap_demo: switching back to station\r\n");
                sap_demo_switch_to_station();

                if (push_cmd == SAP_IDLE_CMD_STOP_CYCLE) {
                    printf(TCP_REPORT_TAG "sap_demo: stop-cycle acknowledged, returning to idle\r\n");
                    sap_demo_switch_to_ap();
                    state = SAP_DEMO_STATE_IDLE;
                    break;
                }

                if (g_sap_demo_stop || (g_sap_demo_cycles > 0 && cycle >= g_sap_demo_cycles)) {
                    state = SAP_DEMO_STATE_EXIT;
                    break;
                }
                qurt_thread_sleep(g_sap_demo_interval_ms);
            }
            break;

        case SAP_DEMO_STATE_EXIT:
        default:
            break;
        }
    }

    if (g_sap_demo_stop) sap_demo_switch_to_station();
    printf(TCP_REPORT_TAG "sap_demo: task exiting after %d cycle(s)\r\n", cycle);
    g_sap_demo_task_handle = NULL;
    vTaskDelete(NULL);
}

static QCLI_Command_Status_t cmd_rtt_sap_demo_start(uint32_t Parameter_Count,
                                                      QCLI_Parameter_t *Parameter_List)
{
    if (Parameter_Count < 7) {
        printf("Usage: rtt_sap_demo_start <ap_idx_list> <cycles> <interval_ms> <ftms> <bw>\r\n");
        printf("                          <ap_ssid> <ap_password|open> [channel] [port] [batch]\r\n");
        printf("  ap_idx_list: comma-separated g_ap_whitelist indices to scan/match against,\r\n");
        printf("               e.g. 0,1,3, or \"all\" to match the whole whitelist. This only\r\n");
        printf("               narrows which scanned APs are OFFERED to the App -- the App\r\n");
        printf("               picks the final ranging set via sap_confirm after negotiation.\r\n");
        printf("  cycles: 0=run forever until rtt_sap_demo_stop, N=stop after N cycles\r\n");
        printf("  batch: station-ranging rounds accumulated (interval_ms apart) before each\r\n");
        printf("         AP-mode push, 1-%d, default 1 (unchanged legacy behavior)\r\n", SAP_DEMO_BATCH_MAX);
        return QCLI_STATUS_USAGE_E;
    }

    if (g_sap_demo_task_handle != NULL) {
        printf(TCP_REPORT_TAG "sap_demo: already running, use rtt_sap_demo_stop first\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    /* wlan_init()/pmInit() only run once WMI_WLAN_ON_CMDID has been processed
     * (WLAN Enable). Without it gdevp's pPmStruct is stale heap content, and
     * the scan path (qapi_WLAN_Start_Scan -> pmSetPowerMode) dereferences it
     * and crashes. Fail fast with a clear message instead of a bus fault. */
    qapi_WLAN_Enable_e wlan_enabled = QAPI_WLAN_DISABLE_E;
    if (qapi_WLAN_Enabled(&wlan_enabled) != QAPI_OK || wlan_enabled != QAPI_WLAN_ENABLE_E) {
        printf(TCP_REPORT_TAG "sap_demo: WLAN not enabled yet, run 'WLAN Enable' first\r\n");
        return QCLI_STATUS_ERROR_E;
    }

    g_sap_demo_whitelist_range_cnt = 0;
    if (strcmp((char *)Parameter_List[0].String_Value, "all") != 0) {
        char idx_buf[64];
        char *saveptr;
        strlcpy(idx_buf, (char *)Parameter_List[0].String_Value, sizeof(idx_buf));
        char *tok = strtok_r(idx_buf, ",", &saveptr);
        while (tok && g_sap_demo_whitelist_range_cnt < SAP_DEMO_MAX_APS) {
            int idx = atoi(tok);
            if (idx < 0 || idx >= AP_WHITELIST_CNT) {
                printf("sap_demo: ap index %d out of range (0-%d)\r\n", idx, AP_WHITELIST_CNT - 1);
                return QCLI_STATUS_ERROR_E;
            }
            g_sap_demo_whitelist_range[g_sap_demo_whitelist_range_cnt++] = idx;
            tok = strtok_r(NULL, ",", &saveptr);
        }
        if (g_sap_demo_whitelist_range_cnt == 0) {
            printf("sap_demo: no valid AP indices given\r\n");
            return QCLI_STATUS_ERROR_E;
        }
    }
    g_sap_demo_ap_cnt = 0; /* filled by negotiate phase once App confirms */

    g_sap_demo_cycles      = atoi((char *)Parameter_List[1].String_Value);
    g_sap_demo_interval_ms = (uint32_t)atoi((char *)Parameter_List[2].String_Value);
    g_sap_demo_ftms        = (uint8_t)atoi((char *)Parameter_List[3].String_Value);
    g_sap_demo_bw          = (uint8_t)atoi((char *)Parameter_List[4].String_Value);
    strlcpy(g_sap_demo_ssid, (char *)Parameter_List[5].String_Value, sizeof(g_sap_demo_ssid));
    strlcpy(g_sap_demo_pass, (char *)Parameter_List[6].String_Value, sizeof(g_sap_demo_pass));
    g_sap_demo_channel = (Parameter_Count >= 8) ? atoi((char *)Parameter_List[7].String_Value) : 36;
    g_sap_demo_port    = (Parameter_Count >= 9) ? (uint16_t)atoi((char *)Parameter_List[8].String_Value) : 8080;
    g_sap_demo_batch   = 1;
    if (Parameter_Count >= 10) {
        int batch = atoi((char *)Parameter_List[9].String_Value);
        if (batch < 1 || batch > SAP_DEMO_BATCH_MAX) {
            printf("sap_demo: batch %d out of range (1-%d)\r\n", batch, SAP_DEMO_BATCH_MAX);
            return QCLI_STATUS_ERROR_E;
        }
        g_sap_demo_batch = batch;
    }

    printf(TCP_REPORT_TAG "sap_demo: starting whitelist_range_cnt=%d cycles=%d interval=%ums ftms=%u bw=%u ssid=%s ch=%d port=%u batch=%d\r\n",
           g_sap_demo_whitelist_range_cnt, g_sap_demo_cycles, g_sap_demo_interval_ms,
           g_sap_demo_ftms, g_sap_demo_bw, g_sap_demo_ssid, g_sap_demo_channel, g_sap_demo_port,
           g_sap_demo_batch);

    g_sap_demo_stop = 0;
    BaseType_t task_ret = nt_qurt_thread_create(sap_demo_task_fn, "rtt_sap_demo",
                                                WIFI_MNGR_TASK_STACK_SIZE * 4,
                                                NULL, 7, &g_sap_demo_task_handle);
    if (task_ret != pdPASS) {
        printf(TCP_REPORT_TAG "sap_demo: failed to create task\r\n");
        return QCLI_STATUS_ERROR_E;
    }
    return QCLI_STATUS_SUCCESS_E;
}

static QCLI_Command_Status_t cmd_rtt_sap_demo_stop(uint32_t Parameter_Count,
                                                    QCLI_Parameter_t *Parameter_List)
{
    (void)Parameter_Count; (void)Parameter_List;
    if (g_sap_demo_task_handle == NULL) {
        printf(TCP_REPORT_TAG "sap_demo: not running\r\n");
        return QCLI_STATUS_SUCCESS_E;
    }
    g_sap_demo_stop = 1;
    if (g_sap_demo_listen_sock >= 0) closesocket(g_sap_demo_listen_sock);
    printf(TCP_REPORT_TAG "sap_demo: stop requested, will exit after current phase and switch back to station\r\n");
    return QCLI_STATUS_SUCCESS_E;
}

#endif // NT_FN_RTT_SAP_DEMO
#endif

const QCLI_Command_t rtt_cmd_list[] =
{
#ifdef NT_FN_FTM
    {cmd_RTT_Cfg,   "rtt_cfg",   "[ftms=N] [delta=N] [asap=0|1] [bw=N] [dur=N] [period=N] [cal=HEX]", "Configure RTT/FTM"},
    {cmd_RTT_Start, "rtt_start", "<mac_addr> [count]", "Start RTT/FTM measurement"},
    {cmd_RTT_Status,"rtt_status","", "Show RTT status"},
#endif // NT_FN_FTM
#ifdef NT_FN_FTM
    { cmd_set_rtt_base_delay, "set_base_delay", "<ps|cal|clr>", "Set offset: ps=value(skip whitelist), cal=0ps(calibration), clr=restore whitelist"},
    { cmd_set_fac_th, "set_fac_th", "<1|2> [value|default]", "Get/set RACTL FAC_TH_FACT_1/2 threshold (0-63)"},
    { cmd_set_fac_ctrl, "set_fac_ctrl", "[ep=0|1] [amp=0|1] [default]", "Get/set RACTL FAC_CTRL EARLY_PEAK/AMP_CORRECT bits"},
#endif // NT_FN_FTM
#ifdef NT_FN_RTT_DEMO
    {cmd_rtt_ap_add,    "rtt_ap_add",    "<bssid> <channel> <x_m> <y_m>",  "Add anchor AP for positioning"},
    {cmd_rtt_ap_clear,  "rtt_ap_clear",  "",                                "Clear anchor AP list"},
    {cmd_rtt_range,     "rtt_range",     "<bssid> <channel> [ftms] [bw]",   "Single-AP unassoc FTM ranging (debug)"},
    {cmd_rtt_locate,    "rtt_locate",    "[ftms_per_burst] [format_bw]",    "Start unassociated multi-AP FTM positioning"},
    {cmd_set_phy_delay, "set_phy_delay", "[value_ps]",                      "Get/set total offset (ps); 0=use default 23365ps"},
    {cmd_rtt_tcp_start, "rtt_tcp_start", "<server_ip> <port>",              "Connect to Android App and report FTM results via TCP"},
    {cmd_rtt_tcp_stop,  "rtt_tcp_stop",  "",                                "Disconnect TCP session"},
    {cmd_rtt_bench,     "rtt_bench",     "<mode:0|1|2> <ap_idx_list> <rounds> [ftms] [bw] [offset] [ssid] [password]", "Run N rounds unassoc FTM; mode 0=disconnected,1=stay connected,2=reconnect each round (mode 2 needs ssid/password, or set via rtt_tcp_start first)"},
#ifdef NT_FN_RTT_AP_TEST
    {cmd_rtt_ap_test_start, "rtt_ap_test_start", "<ssid> <password|open> [channel] [port]", "[DEBUG] Switch 730 to SoftAP mode and run a minimal TCP server (smoke test only)"},
    {cmd_rtt_ap_test_stop,  "rtt_ap_test_stop",  "",                                        "[DEBUG] Stop the AP-mode TCP server started by rtt_ap_test_start"},
#endif
#ifdef NT_FN_RTT_SAP_DEMO
    {cmd_rtt_sap_demo_start, "rtt_sap_demo_start", "<ap_idx_list> <cycles> <interval_ms> <ftms> <bw> <ap_ssid> <ap_password|open> [channel] [port] [batch]", "Loop: unassoc FTM ranging (station) -> SoftAP -> push ftm_result over TCP -> back to station"},
    {cmd_rtt_sap_demo_stop,  "rtt_sap_demo_stop",  "",                                       "Stop the sap_demo loop after the current phase, leaving device in station mode"},
#endif
#endif
};

const QCLI_Command_Group_t rtt_cmd_group =
{
    "RTT",
    sizeof(rtt_cmd_list) / sizeof(QCLI_Command_t),
    rtt_cmd_list
};

void Initialize_RTT_Demo(void)
{
#ifdef NT_FN_FTM
    extern void nt_rtt_register_notify_callback(void (*callback)(int64_t));
    nt_rtt_register_notify_callback(nt_rtt_demo_notify);
#endif
#ifdef NT_FN_RTT_DEMO
    nt_unassoc_ftm_init();
#endif
    
    qcli_rtt_group = QCLI_Register_Command_Group(NULL, &rtt_cmd_group);
    if (qcli_rtt_group) {
        printf("RTT Demo Initialized.");
    } else {
        printf("RTT Demo Register FAIL!");
    }
}

void app_init(void)
{
    UART_SEND_DIRECT("app_init entry\r\n");
    // register app console commands here if have
#ifdef CONFIG_FWUP_DEMO
    Initialize_FwUpgrade_Demo();
#endif
    Initialize_Crypto_Demo();
#ifdef CONFIG_QCSPI_HFC_TEST
    extern void Initialize_qcspi_hfc_Demo(void);
    Initialize_qcspi_hfc_Demo();
#endif
#if CONFIG_MPU_DEMO
    Initialize_MPU_Demo();
#endif
#ifdef CONFIG_MGMT_FILTER_DEMO
    Initialize_Mgmt_Filter_Demo();
#endif
#if defined(CONFIG_MBEDTLS_AES_ALT) || defined(CONFIG_MBEDTLS_CCM_ALT) || defined(CONFIG_MBEDTLS_SHA_ALT)
    Initialize_Qcc_Demo();
#endif
#ifdef CONFIG_SECUREFS_DEMO
    Initialize_SecureFs_Demo();
#endif
    UART_SEND_DIRECT("app_init over\r\n");
}

void app_main(void)
{
    UART_SEND_DIRECT("app_main entry\r\n");
    UART_SEND_DIRECT("qcli demo!\r\n");
    Initialize_RTT_Demo();
    if (dead_loop) {
        UART_SEND_DIRECT("Dead loop...\r\n");
        while (dead_loop)
            ;
    }
    UART_SEND_DIRECT("app_main over\r\n");
}
