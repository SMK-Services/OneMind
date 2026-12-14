#include "app/menu.h"

#include "common/str_util.h"
#include "db/db.h"
#include "device/device_manager.h"
#include "mqtt/mqtt_client.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MENU_MAX_ROWS 256
#define MENU_MAX_FIELDS 20
#define MENU_MAX_COLS 32
#define MENU_BUF 262144

typedef enum {
    MF_STR = 0,
    MF_INT,
    MF_BOOL,
    MF_CHOICE
} menu_field_type;

typedef struct {
    const char *col;
    const char *label;
    menu_field_type type;
    const char *def;
    const char *choices;
    int lo;
    int hi;
} menu_field;

typedef struct {
    const char *table;
    const char *title;
    const char *help;
    int nfields;
    menu_field fields[MENU_MAX_FIELDS];
    int skip_untouched;
    void (*after_save)(htsn_app *app);
} menu_table_spec;

typedef struct {
    char *v[MENU_MAX_FIELDS];
} menu_row;

typedef struct {
    menu_row rows[MENU_MAX_ROWS];
    int count;
} menu_rows;

static void menu_push_flow_config(htsn_app *app);
static void menu_push_sync_config(htsn_app *app);

static void menu_after_flow(htsn_app *app) { menu_push_flow_config(app); }
static void menu_after_sync(htsn_app *app) { menu_push_sync_config(app); }

static const menu_table_spec SPEC_FRAME_FLOWS = {
    "frame_flows",
    "FrameFlows 802.1Q",
    "Define talker -> listener flows. Create pushes the table to the TSN endpoint.",
    9,
    {
        {"sender", "Sender", MF_STR, "", NULL, 0, 0},
        {"receiver", "Receiver", MF_STR, "", NULL, 0, 0},
        {"pcp", "PCP 0-7", MF_INT, "5", NULL, 0, 7},
        {"vlan_tagged", "Tagged", MF_BOOL, "1", NULL, 0, 0},
        {"arrival_model", "Arrival model", MF_CHOICE, "Periodic",
         "Sporadic|Periodic|Mixed|Burst|Isochronous|Random", 0, 0},
        {"period_ms", "Period ms", MF_INT, "100", NULL, 1, 60000},
        {"jitter_ns", "Jitter ns", MF_INT, "1000", NULL, 0, 1000000000},
        {"burst", "Burst", MF_INT, "1", NULL, 1, 1000},
        {"preempt", "Preempt", MF_BOOL, "0", NULL, 0, 0}
    },
    1,
    menu_after_flow
};

static const menu_table_spec SPEC_TRAFFIC_CLASSES = {
    "traffic_classes",
    "TrafficClassifications 802.1Q",
    "Assign a traffic class to each flow. Empty names become class_N.",
    6,
    {
        {"name", "Name", MF_STR, "", NULL, 0, 0},
        {"flow", "Flow", MF_STR, "", NULL, 0, 0},
        {"express", "Express", MF_BOOL, "0", NULL, 0, 0},
        {"scheduling", "Scheduling", MF_CHOICE, "CBS", "FIFO|CBS", 0, 0},
        {"preempt", "Preempt", MF_BOOL, "0", NULL, 0, 0},
        {"tas_gcl", "TAS GCL", MF_STR, "", NULL, 0, 0}
    },
    1,
    menu_after_flow
};

static const menu_table_spec SPEC_VLAN_CLASSES = {
    "vlan_classifications",
    "VLANClassifications 802.1Q",
    "Map a flow to a VLAN name and VLAN ID. Empty names become vlan_ID.",
    3,
    {
        {"frame", "Frame/flow", MF_STR, "", NULL, 0, 0},
        {"vlan_name", "VLAN name", MF_STR, "", NULL, 0, 0},
        {"vlan_id", "VLAN ID", MF_INT, "100", NULL, 1, 4094}
    },
    1,
    menu_after_flow
};

static const menu_table_spec SPEC_VLAN_CONFIGS = {
    "vlan_configs",
    "VLANConfigs 802.1Q",
    "VLAN membership: classification, send activity and device port.",
    3,
    {
        {"vlan", "VLAN", MF_STR, "", NULL, 0, 0},
        {"send_activity", "SendActivity", MF_CHOICE, "Tagged",
         "Untagged|Priority-tagged|Tagged", 0, 0},
        {"port", "Device port", MF_STR, "", NULL, 0, 0}
    },
    1,
    menu_after_flow
};

static const menu_table_spec SPEC_TXOFF = {
    "tx_offset_configs",
    "TxOffsetConfigs 802.1Q",
    "Per-flow transmit-time offset (phase) in microseconds.",
    4,
    {
        {"sender", "Sender", MF_STR, "", NULL, 0, 0},
        {"flow", "FrameFlow", MF_STR, "", NULL, 0, 0},
        {"period_ms", "Period ms", MF_INT, "100", NULL, 1, 60000},
        {"tx_offset_us", "TxOffset us", MF_INT, "0", NULL, 0, 1000000000}
    },
    1,
    menu_after_flow
};

static const menu_table_spec SPEC_SYNC = {
    "sync_configs",
    "PTP / gPTP settings (SyncConfigs 802.1AS)",
    "Grandmaster is always the RPi. Edit domain, priority, clock quality and intervals.",
    13,
    {
        {"name", "Name", MF_STR, "", NULL, 0, 0},
        {"traffic_class", "TrafficClass", MF_STR, "", NULL, 0, 0},
        {"grandmaster", "Grandmaster", MF_STR, "RPi", NULL, 0, 0},
        {"sync_client", "SyncClient", MF_STR, "STM32", NULL, 0, 0},
        {"delay_mechanism", "DelayMech", MF_CHOICE, "E2E", "E2E|P2P", 0, 0},
        {"peer_delay", "PeerDelay", MF_BOOL, "0", NULL, 0, 0},
        {"domain_number", "Domain", MF_INT, "0", NULL, 0, 127},
        {"gm_priority", "GMPriority", MF_INT, "128", NULL, 0, 255},
        {"clock_class", "ClockClass", MF_INT, "6", NULL, 0, 255},
        {"clock_accuracy", "ClockAcc", MF_INT, "192", NULL, 0, 255},
        {"sync_period_ms", "Sync ms", MF_INT, "1000", NULL, 1, 600000},
        {"announce_interval_ms", "Announce ms", MF_INT, "2000", NULL, 1, 600000},
        {"delay_req_interval_ms", "DelayReq ms", MF_INT, "1000", NULL, 1, 600000}
    },
    1,
    menu_after_sync
};

static const menu_table_spec SPEC_VSWITCH = {
    "vswitch_ports",
    "Virtual TSN Switch ports",
    "Software switch inside the RPi: port, PVID, allowed VLANs, PCP map, CBS, preemption.",
    6,
    {
        {"port", "Port", MF_STR, "1", NULL, 0, 0},
        {"pvid", "PVID", MF_INT, "1", NULL, 1, 4094},
        {"allowed", "Allowed VLANs", MF_STR, "", NULL, 0, 0},
        {"pcpmap", "PCP map", MF_STR, "", NULL, 0, 0},
        {"cbs_kbps", "CBS kbps", MF_INT, "0", NULL, 0, 1000000},
        {"preempt", "Preempt", MF_BOOL, "0", NULL, 0, 0}
    },
    1,
    NULL
};

static int g_color = 1;
static int g_eof = 0;

static void menu_clear(void) {
    if (isatty(STDOUT_FILENO) && g_color) printf("\033[2J\033[H");
}

static void menu_line(void) {
    printf("--------------------------------------------------------------------------------\n");
}

static void menu_banner(const char *title, const char *subtitle) {
    printf("\n");
    menu_line();
    if (g_color) printf("\033[1;36m");
    printf("  %s\n", title);
    if (g_color) printf("\033[0m");
    if (subtitle && subtitle[0]) printf("  %s\n", subtitle);
    menu_line();
}

static void menu_pause(void) {
    char buf[32];
    printf("\nPress Enter to continue...");
    fflush(stdout);
    if (!fgets(buf, sizeof(buf), stdin)) buf[0] = '\0';
}

static int menu_read_line(const char *prompt, char *out, size_t cap) {
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(out, (int)cap, stdin)) {
        out[0] = '\0';
        g_eof = 1;
        return 0;
    }
    out[strcspn(out, "\r\n")] = '\0';
    return 1;
}

static void menu_read_str(const char *label, const char *def, char *out, size_t cap) {
    char prompt[HTSN_MAX_STR * 2];
    if (def && def[0])
        snprintf(prompt, sizeof(prompt), "  %s [%s]: ", label, def);
    else
        snprintf(prompt, sizeof(prompt), "  %s: ", label);
    menu_read_line(prompt, out, cap);
    if (out[0] == '\0' && def) htsn_strlcpy(out, def, cap);
    if (g_eof) htsn_strlcpy(out, def ? def : "", cap);
}

static int menu_read_int(const char *label, int def, int lo, int hi) {
    char buf[128];
    for (;;) {
        char prompt[HTSN_MAX_STR * 2];
        snprintf(prompt, sizeof(prompt), "  %s [%d]: ", label, def);
        menu_read_line(prompt, buf, sizeof(buf));
        if (g_eof) return def;
        if (buf[0] == '\0') return def;
        char *end = NULL;
        long v = strtol(buf, &end, 10);
        if (end && *end == '\0' && v >= lo && v <= hi) return (int)v;
        printf("  Invalid value, expected %d..%d.\n", lo, hi);
    }
}

static int menu_read_bool(const char *label, int def) {
    char buf[128];
    for (;;) {
        char prompt[HTSN_MAX_STR * 2];
        snprintf(prompt, sizeof(prompt), "  %s [%s]: ", label, def ? "on" : "off");
        menu_read_line(prompt, buf, sizeof(buf));
        if (g_eof) return def ? 1 : 0;
        if (buf[0] == '\0') return def ? 1 : 0;
        if (!strcasecmp(buf, "on") || !strcasecmp(buf, "yes") ||
            !strcasecmp(buf, "true") || !strcmp(buf, "1") || !strcasecmp(buf, "y"))
            return 1;
        if (!strcasecmp(buf, "off") || !strcasecmp(buf, "no") ||
            !strcasecmp(buf, "false") || !strcmp(buf, "0") || !strcasecmp(buf, "n"))
            return 0;
        printf("  Please answer on/off.\n");
    }
}

static int menu_confirm(const char *question, int def) {
    char prompt[HTSN_MAX_STR * 2];
    char buf[128];
    snprintf(prompt, sizeof(prompt), "%s [%s]: ", question, def ? "Y/n" : "y/N");
    menu_read_line(prompt, buf, sizeof(buf));
    if (g_eof) return 0;
    if (buf[0] == '\0') return def ? 1 : 0;
    if (!strcasecmp(buf, "y") || !strcasecmp(buf, "yes") || !strcmp(buf, "1")) return 1;
    if (!strcasecmp(buf, "n") || !strcasecmp(buf, "no") || !strcmp(buf, "0")) return 0;
    return def ? 1 : 0;
}

static int menu_read_choice(const char *label, const char *choices, const char *def) {
    char tmp[512];
    char *opts[32];
    int n = 0;
    htsn_strlcpy(tmp, choices ? choices : "", sizeof(tmp));
    char *save = NULL;
    for (char *t = strtok_r(tmp, "|", &save); t && n < 32; t = strtok_r(NULL, "|", &save))
        opts[n++] = t;
    if (n == 0) return 0;
    int defidx = 1;
    if (def) {
        for (int i = 0; i < n; i++) {
            if (!strcasecmp(opts[i], def)) {
                defidx = i + 1;
                break;
            }
        }
    }
    printf("  %s: ", label);
    for (int i = 0; i < n; i++) printf("%d=%s ", i + 1, opts[i]);
    printf("\n");
    for (;;) {
        char buf[128];
        char prompt[HTSN_MAX_STR * 2];
        snprintf(prompt, sizeof(prompt), "  select [%d]: ", defidx);
        menu_read_line(prompt, buf, sizeof(buf));
        if (g_eof) return defidx - 1;
        if (buf[0] == '\0') return defidx - 1;
        char *end = NULL;
        long v = strtol(buf, &end, 10);
        if (end && *end == '\0' && v >= 1 && v <= n) return (int)v - 1;
        for (int i = 0; i < n; i++) {
            if (!strcasecmp(opts[i], buf)) return i;
        }
        printf("  Invalid choice.\n");
    }
}

static int menu_db_exec(htsn_db *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db->handle, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        printf("  DB error: %s\n", err ? err : "unknown");
        sqlite3_free(err);
        return 0;
    }
    return 1;
}

static int menu_db_count(htsn_db *db, const char *table) {
    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s;", table);
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    return n;
}

static void menu_setting_get(htsn_db *db, const char *key, char *out, size_t cap,
                             const char *def) {
    out[0] = '\0';
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->handle, "SELECT value FROM settings WHERE key=?;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *v = sqlite3_column_text(st, 0);
            if (v) htsn_strlcpy(out, (const char *)v, cap);
        }
        sqlite3_finalize(st);
    }
    if (out[0] == '\0' && def) htsn_strlcpy(out, def, cap);
}

static void menu_setting_set(htsn_db *db, const char *key, const char *value) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->handle,
        "INSERT OR REPLACE INTO settings(key,value) VALUES(?,?);",
        -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, value ? value : "", -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

static void menu_print_table(htsn_db *db, const char *title, const char *sql,
                             const char *empty) {
    char **res = NULL;
    int nrow = 0, ncol = 0;
    char *err = NULL;
    int rc = sqlite3_get_table(db->handle, sql, &res, &nrow, &ncol, &err);
    printf("\n%s\n", title ? title : "");
    if (rc != SQLITE_OK) {
        printf("  DB error: %s\n", err ? err : "unknown");
        sqlite3_free(err);
        return;
    }
    if (nrow == 0) {
        printf("  %s\n", empty ? empty : "(no rows)");
        sqlite3_free_table(res);
        return;
    }
    int total_cols = ncol;
    int cols = total_cols < MENU_MAX_COLS ? total_cols : MENU_MAX_COLS;
    int widths[MENU_MAX_COLS];
    for (int c = 0; c < cols; c++) {
        widths[c] = (int)strlen(res[c] ? res[c] : "");
        if (widths[c] < 3) widths[c] = 3;
    }
    for (int r = 0; r < nrow; r++) {
        for (int c = 0; c < cols; c++) {
            const char *cell = res[(r + 1) * total_cols + c];
            int len = (int)strlen(cell ? cell : "");
            if (len > widths[c]) widths[c] = len;
        }
    }
    for (int c = 0; c < cols; c++) if (widths[c] > 36) widths[c] = 36;
    printf("  %-4s", "#");
    for (int c = 0; c < cols; c++) printf(" %-*.*s", widths[c], widths[c], res[c] ? res[c] : "");
    printf("\n");
    for (int c = 0; c <= cols; c++) {
        int w = (c == 0) ? 4 : widths[c - 1];
        printf("  ");
        for (int k = 0; k < w; k++) putchar('-');
    }
    printf("\n");
    for (int r = 0; r < nrow; r++) {
        printf("  %-4d", r + 1);
        for (int c = 0; c < cols; c++) {
            const char *cell = res[(r + 1) * total_cols + c];
            printf(" %-*.*s", widths[c], widths[c], cell ? cell : "");
        }
        printf("\n");
    }
    sqlite3_free_table(res);
}

static const char *menu_opcua_cli(void) {
    static char path[PATH_MAX];
    static int done = 0;
    if (done) return path[0] ? path : NULL;
    done = 1;
    const char *env = getenv("HTSN_OPCUA_CLI");
    if (env && env[0] && access(env, X_OK) == 0) {
        htsn_strlcpy(path, env, sizeof(path));
        return path;
    }
    const char *cands[] = {
        "rpi-tsn/htsn_opcua_cli",
        "./rpi-tsn/htsn_opcua_cli",
        "build/htsn_opcua_cli",
        "./build/htsn_opcua_cli"
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (access(cands[i], X_OK) == 0) {
            htsn_strlcpy(path, cands[i], sizeof(path));
            return path;
        }
    }
    const char *penv = getenv("PATH");
    if (penv) {
        char tmp[PATH_MAX];
        htsn_strlcpy(tmp, penv, sizeof(tmp));
        char *save = NULL;
        for (char *d = strtok_r(tmp, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
            char full[PATH_MAX];
            snprintf(full, sizeof(full), "%s/htsn_opcua_cli", d);
            if (access(full, X_OK) == 0) {
                htsn_strlcpy(path, full, sizeof(path));
                return path;
            }
        }
    }
    path[0] = '\0';
    return NULL;
}

static int menu_opcua_write_json(const char *node, const char *json) {
    const char *cli = menu_opcua_cli();
    if (!cli) {
        printf("  htsn_opcua_cli not found; build rpi-tsn/htsn_opcua_cli or set HTSN_OPCUA_CLI.\n");
        return 0;
    }
    char tmp[] = "/tmp/htsn_menu_json_XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) {
        printf("  Could not create temp file: %s\n", strerror(errno));
        return 0;
    }
    size_t len = strlen(json);
    ssize_t wr = write(fd, json, len);
    close(fd);
    if (wr != (ssize_t)len) {
        printf("  Could not write temp JSON.\n");
        unlink(tmp);
        return 0;
    }
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "'%s' write-json %s '%s' 2>&1", cli, node, tmp);
    FILE *p = popen(cmd, "r");
    int ok = 0;
    if (p) {
        char line[256];
        while (fgets(line, sizeof(line), p)) {
            printf("  %s", line);
            if (strstr(line, "ok")) ok = 1;
        }
        int rc = pclose(p);
        if (rc == 0) ok = 1;
    }
    unlink(tmp);
    return ok;
}

static int menu_opcua_write(const char *node, const char *value) {
    const char *cli = menu_opcua_cli();
    if (!cli) {
        printf("  htsn_opcua_cli not found; build rpi-tsn/htsn_opcua_cli or set HTSN_OPCUA_CLI.\n");
        return 0;
    }
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "'%s' write %s '%s' 2>&1", cli, node, value);
    int rc = system(cmd);
    printf("  %s %s\n", rc == 0 ? "wrote" : "write failed:", node);
    return rc == 0;
}

static void menu_opcua_read(void) {
    const char *cli = menu_opcua_cli();
    if (!cli) {
        printf("  OPC UA helper not found (rpi-tsn/htsn_opcua_cli).\n");
        return;
    }
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "'%s' read 2>/dev/null", cli);
    FILE *p = popen(cmd, "r");
    if (!p) {
        printf("  Could not run OPC UA helper.\n");
        return;
    }
    char line[2048];
    int any = 0;
    while (fgets(line, sizeof(line), p)) {
        printf("  %s", line);
        any = 1;
    }
    pclose(p);
    if (!any) printf("  (no telemetry; endpoint/OPC UA server may be offline)\n");
}

static void menu_mqtt_cb(const char *topic, const char *payload, size_t len, void *ud) {
    (void)len;
    (void)ud;
    printf("  %s | %s\n", topic, payload ? payload : "");
    fflush(stdout);
}

static void menu_mqtt_listen(htsn_app *app, const char *topic, int seconds) {
    if (app->config.mqtt_host[0] == '\0') {
        printf("  MQTT host not configured.\n");
        return;
    }
    htsn_mqtt_client *c = htsn_mqtt_client_create(app->bus);
    if (!c) {
        printf("  Could not create MQTT listener.\n");
        return;
    }
    htsn_mqtt_client_set_message_cb(c, menu_mqtt_cb, NULL);
    htsn_error e = htsn_mqtt_client_connect(c, app->config.mqtt_host, app->config.mqtt_port,
                                            "htsn-menu-listen",
                                            app->config.mqtt_user[0] ? app->config.mqtt_user : NULL,
                                            app->config.mqtt_pass[0] ? app->config.mqtt_pass : NULL);
    if (e != HTSN_OK) {
        printf("  MQTT connect failed.\n");
        htsn_mqtt_client_destroy(c);
        return;
    }
    htsn_mqtt_client_subscribe(c, topic);
    htsn_mqtt_client_loop_start(c);
    printf("  Listening on %s for %d s...\n", topic, seconds);
    for (int i = 0; i < seconds; i++) sleep(1);
    htsn_mqtt_client_loop_stop(c);
    htsn_mqtt_client_destroy(c);
}

static void menu_publish(htsn_app *app, const char *topic, const char *payload) {
    if (!app->mqtt) {
        printf("  MQTT is not connected (start a broker or pass --mqtt-host).\n");
        return;
    }
    htsn_error e = htsn_mqtt_client_publish(app->mqtt, topic, payload);
    printf("  %s %s\n", e == HTSN_OK ? "published" : "publish failed:", topic);
}

static void menu_json_escape(FILE *f, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (*p < 0x20) fprintf(f, "\\u%04x", *p);
            else fputc(*p, f);
            break;
        }
    }
}

static int menu_field_index(const menu_table_spec *spec, const char *col) {
    for (int i = 0; i < spec->nfields; i++) {
        if (!strcmp(spec->fields[i].col, col)) return i;
    }
    return -1;
}

static void menu_rows_free(menu_rows *rows) {
    for (int r = 0; r < rows->count; r++) {
        for (int c = 0; c < MENU_MAX_FIELDS; c++) {
            free(rows->rows[r].v[c]);
            rows->rows[r].v[c] = NULL;
        }
    }
    rows->count = 0;
}

static int menu_rows_load(htsn_db *db, const menu_table_spec *spec, menu_rows *rows) {
    menu_rows_free(rows);
    char sql[2048];
    size_t pos = 0;
    pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, "SELECT ");
    for (int i = 0; i < spec->nfields; i++) {
        pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, "%s%s",
                                i ? "," : "", spec->fields[i].col);
    }
    snprintf(sql + pos, sizeof(sql) - pos, " FROM %s ORDER BY rowid;", spec->table);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &st, NULL) != SQLITE_OK) {
        printf("  DB error: %s\n", sqlite3_errmsg(db->handle));
        return 0;
    }
    while (sqlite3_step(st) == SQLITE_ROW && rows->count < MENU_MAX_ROWS) {
        menu_row *row = &rows->rows[rows->count];
        memset(row, 0, sizeof(*row));
        for (int i = 0; i < spec->nfields; i++) {
            const unsigned char *v = sqlite3_column_text(st, i);
            row->v[i] = strdup(v ? (const char *)v : "");
            if (!row->v[i]) row->v[i] = strdup("");
        }
        rows->count++;
    }
    sqlite3_finalize(st);
    return 1;
}

static const char *menu_value_display(const menu_field *f, const char *value) {
    if (f->type == MF_BOOL) return (value && atoi(value)) ? "on" : "off";
    return value ? value : "";
}

static void menu_rows_print(const menu_table_spec *spec, const menu_rows *rows) {
    int widths[MENU_MAX_FIELDS];
    for (int i = 0; i < spec->nfields; i++) {
        widths[i] = (int)strlen(spec->fields[i].label);
        if (widths[i] < 4) widths[i] = 4;
    }
    for (int r = 0; r < rows->count; r++) {
        for (int i = 0; i < spec->nfields; i++) {
            int len = (int)strlen(menu_value_display(&spec->fields[i], rows->rows[r].v[i]));
            if (len > widths[i]) widths[i] = len;
        }
    }
    for (int i = 0; i < spec->nfields; i++) if (widths[i] > 28) widths[i] = 28;
    printf("\n  %-4s", "#");
    for (int i = 0; i < spec->nfields; i++)
        printf(" %-*.*s", widths[i], widths[i], spec->fields[i].label);
    printf("\n");
    for (int i = 0; i <= spec->nfields; i++) {
        int w = (i == 0) ? 4 : widths[i - 1];
        printf("  ");
        for (int k = 0; k < w; k++) putchar('-');
    }
    printf("\n");
    if (rows->count == 0) {
        printf("  (empty - choose 1 to add a row)\n");
        return;
    }
    for (int r = 0; r < rows->count; r++) {
        printf("  %-4d", r + 1);
        for (int i = 0; i < spec->nfields; i++) {
            const char *v = menu_value_display(&spec->fields[i], rows->rows[r].v[i]);
            printf(" %-*.*s", widths[i], widths[i], v);
        }
        printf("\n");
    }
}

static int menu_is_default(const menu_field *f, const char *value) {
    const char *def = f->def ? f->def : "";
    const char *val = value ? value : "";
    if (f->type == MF_INT || f->type == MF_BOOL)
        return atoi(val) == atoi(def);
    return strcmp(val, def) == 0;
}

static void menu_row_default(const menu_table_spec *spec, menu_row *row) {
    memset(row, 0, sizeof(*row));
    for (int i = 0; i < spec->nfields; i++)
        row->v[i] = strdup(spec->fields[i].def ? spec->fields[i].def : "");
}

static void menu_ask_field(const menu_field *f, const char *current, char *out, size_t cap) {
    const char *def = current ? current : (f->def ? f->def : "");
    if (f->type == MF_BOOL) {
        int v = menu_read_bool(f->label, atoi(def) ? 1 : 0);
        snprintf(out, cap, "%d", v);
    } else if (f->type == MF_INT) {
        int v = menu_read_int(f->label, atoi(def), f->lo, f->hi);
        snprintf(out, cap, "%d", v);
    } else if (f->type == MF_CHOICE) {
        int idx = menu_read_choice(f->label, f->choices, def);
        char tmp[512];
        htsn_strlcpy(tmp, f->choices ? f->choices : "", sizeof(tmp));
        char *save = NULL;
        int i = 0;
        for (char *t = strtok_r(tmp, "|", &save); t; t = strtok_r(NULL, "|", &save), i++) {
            if (i == idx) {
                htsn_strlcpy(out, t, cap);
                return;
            }
        }
        htsn_strlcpy(out, def, cap);
    } else {
        char prompt[HTSN_MAX_STR * 2];
        if (def[0]) snprintf(prompt, sizeof(prompt), "  %s [%s, '-' clears]: ", f->label, def);
        else snprintf(prompt, sizeof(prompt), "  %s: ", f->label);
        menu_read_line(prompt, out, cap);
        if (out[0] == '\0') htsn_strlcpy(out, def, cap);
        else if (!strcmp(out, "-")) out[0] = '\0';
    }
}

static void menu_auto_name(const menu_table_spec *spec, menu_rows *rows, int index) {
    menu_row *row = &rows->rows[index];
    int idx = -1;
    char tmp[512];
    if (!strcmp(spec->table, "traffic_classes")) {
        idx = menu_field_index(spec, "name");
        if (idx >= 0 && row->v[idx][0] == '\0') {
            snprintf(tmp, sizeof(tmp), "class_%d", index + 1);
            free(row->v[idx]);
            row->v[idx] = strdup(tmp);
        }
    } else if (!strcmp(spec->table, "vlan_classifications")) {
        idx = menu_field_index(spec, "vlan_name");
        int ididx = menu_field_index(spec, "vlan_id");
        if (idx >= 0 && row->v[idx][0] == '\0') {
            snprintf(tmp, sizeof(tmp), "vlan_%s", ididx >= 0 ? row->v[ididx] : "100");
            free(row->v[idx]);
            row->v[idx] = strdup(tmp);
        }
    } else if (!strcmp(spec->table, "vlan_configs")) {
        idx = menu_field_index(spec, "vlan");
        if (idx >= 0 && row->v[idx][0] == '\0') {
            snprintf(tmp, sizeof(tmp), "vlan_%d", index + 1);
            free(row->v[idx]);
            row->v[idx] = strdup(tmp);
        }
    } else if (!strcmp(spec->table, "sync_configs")) {
        idx = menu_field_index(spec, "name");
        if (idx >= 0 && row->v[idx][0] == '\0') {
            snprintf(tmp, sizeof(tmp), "sync_%d", index + 1);
            free(row->v[idx]);
            row->v[idx] = strdup(tmp);
        }
    }
}

static int menu_save_rows(htsn_app *app, const menu_table_spec *spec, menu_rows *rows) {
    int kept = 0;
    for (int r = 0; r < rows->count; r++) {
        int skip = 0;
        if (spec->skip_untouched) {
            skip = 1;
            for (int i = 0; i < spec->nfields; i++) {
                if (!menu_is_default(&spec->fields[i], rows->rows[r].v[i])) {
                    skip = 0;
                    break;
                }
            }
        }
        if (!strcmp(spec->table, "vswitch_ports")) {
            int pid = menu_field_index(spec, "port");
            if (pid >= 0 && (rows->rows[r].v[pid][0] == '\0')) skip = 1;
        }
        if (skip) {
            for (int i = 0; i < spec->nfields; i++) free(rows->rows[r].v[i]);
            continue;
        }
        if (kept != r) rows->rows[kept] = rows->rows[r];
        menu_auto_name(spec, rows, kept);
        kept++;
    }
    rows->count = kept;
    if (rows->count == 0) {
        printf("\n  Nothing to save (all rows are defaults/empty).\n");
        return 0;
    }
    char cols[1024];
    char ph[256];
    size_t cp = 0, pp = 0;
    for (int i = 0; i < spec->nfields; i++) {
        cp += (size_t)snprintf(cols + cp, sizeof(cols) - cp, "%s%s",
                               i ? "," : "", spec->fields[i].col);
        pp += (size_t)snprintf(ph + pp, sizeof(ph) - pp, "%s?", i ? "," : "");
    }
    char ins[2048];
    snprintf(ins, sizeof(ins), "INSERT INTO %s (%s) VALUES (%s);", spec->table, cols, ph);
    if (!menu_db_exec(&app->db, "BEGIN;")) return 0;
    char del[256];
    snprintf(del, sizeof(del), "DELETE FROM %s;", spec->table);
    if (!menu_db_exec(&app->db, del)) {
        menu_db_exec(&app->db, "ROLLBACK;");
        return 0;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle, ins, -1, &st, NULL) != SQLITE_OK) {
        printf("  DB prepare error: %s\n", sqlite3_errmsg(app->db.handle));
        menu_db_exec(&app->db, "ROLLBACK;");
        return 0;
    }
    int rc = 1;
    for (int r = 0; r < rows->count; r++) {
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        for (int i = 0; i < spec->nfields; i++) {
            const char *v = rows->rows[r].v[i] ? rows->rows[r].v[i] : "";
            sqlite3_bind_text(st, i + 1, v, -1, SQLITE_TRANSIENT);
        }
        if (sqlite3_step(st) != SQLITE_DONE) {
            printf("  DB insert error: %s\n", sqlite3_errmsg(app->db.handle));
            rc = 0;
            break;
        }
    }
    sqlite3_finalize(st);
    if (!rc) {
        menu_db_exec(&app->db, "ROLLBACK;");
        return 0;
    }
    menu_db_exec(&app->db, "COMMIT;");
    printf("\n  Saved %d row(s) to %s.\n", rows->count, spec->table);
    if (spec->after_save) spec->after_save(app);
    return 1;
}

static void menu_table_editor(htsn_app *app, const menu_table_spec *spec) {
    menu_rows rows;
    memset(&rows, 0, sizeof(rows));
    menu_rows_load(&app->db, spec, &rows);
    int dirty = 0;
    for (;;) {
        if (g_eof) break;
        menu_clear();
        menu_banner(spec->title, spec->help);
        menu_rows_print(spec, &rows);
        printf("\n  1) Add row\n");
        printf("  2) Edit row\n");
        printf("  3) Delete row\n");
        printf("  4) Save / Create (replace table)\n");
        printf("  5) Reload from database\n");
        printf("  0) Back\n");
        if (dirty) printf("  (unsaved changes)\n");
        int ch = menu_read_int("Select", 0, 0, 5);
        if (ch == 0) {
            if (dirty && !menu_confirm("Discard unsaved changes?", 0)) continue;
            break;
        }
        if (ch == 1) {
            if (rows.count >= MENU_MAX_ROWS) {
                printf("  Row limit reached (%d).\n", MENU_MAX_ROWS);
                menu_pause();
                continue;
            }
            menu_row *row = &rows.rows[rows.count];
            menu_row_default(spec, row);
            printf("\n  New row (blank keeps default):\n");
            for (int i = 0; i < spec->nfields; i++) {
                char tmp[HTSN_MAX_STR];
                menu_ask_field(&spec->fields[i], NULL, tmp, sizeof(tmp));
                free(row->v[i]);
                row->v[i] = strdup(tmp);
            }
            rows.count++;
            dirty = 1;
        } else if (ch == 2) {
            if (rows.count == 0) {
                printf("  No rows.\n");
                menu_pause();
                continue;
            }
            int idx = menu_read_int("Row number", 1, 1, rows.count) - 1;
            menu_row tmp;
            memset(&tmp, 0, sizeof(tmp));
            printf("\n  Editing row %d (blank keeps current):\n", idx + 1);
            for (int i = 0; i < spec->nfields; i++) {
                char val[HTSN_MAX_STR];
                menu_ask_field(&spec->fields[i], rows.rows[idx].v[i], val, sizeof(val));
                tmp.v[i] = strdup(val);
            }
            for (int i = 0; i < spec->nfields; i++) free(rows.rows[idx].v[i]);
            rows.rows[idx] = tmp;
            dirty = 1;
        } else if (ch == 3) {
            if (rows.count == 0) {
                printf("  No rows.\n");
                menu_pause();
                continue;
            }
            int idx = menu_read_int("Row number", 1, 1, rows.count) - 1;
            if (!menu_confirm("Delete this row?", 0)) continue;
            for (int i = 0; i < spec->nfields; i++) free(rows.rows[idx].v[i]);
            for (int r = idx; r + 1 < rows.count; r++) rows.rows[r] = rows.rows[r + 1];
            rows.count--;
            dirty = 1;
        } else if (ch == 4) {
            if (menu_save_rows(app, spec, &rows)) dirty = 0;
            menu_pause();
        } else if (ch == 5) {
            if (dirty && !menu_confirm("Discard unsaved changes?", 0)) continue;
            menu_rows_load(&app->db, spec, &rows);
            dirty = 0;
        }
    }
    menu_rows_free(&rows);
}

static void menu_append_int(char *buf, size_t cap, size_t *len, long long v) {
    if (cap == 0 || *len >= cap - 1) return;
    int n = snprintf(buf + *len, cap - *len, "%s%lld", *len ? "," : "", v);
    if (n > 0 && (size_t)n < cap - *len) *len += (size_t)n;
}

static int menu_model_index(const char *s) {
    const char *models[] = {"Sporadic", "Periodic", "Mixed", "Burst", "Isochronous", "Random"};
    for (int i = 0; i < 6; i++) if (s && !strcasecmp(s, models[i])) return i;
    return 1;
}

static void menu_push_flow_config(htsn_app *app) {
    static char pcp[8192], vlan[8192], model[8192], period[8192];
    static char jitter[8192], burst[8192], txoff[8192], express[8192], labels[65536];
    size_t lp = 0, lv = 0, lm = 0, lper = 0, lj = 0, lb = 0, ltx = 0, le = 0, ll = 0;
    pcp[0] = vlan[0] = model[0] = period[0] = jitter[0] = burst[0] = txoff[0] = express[0] = labels[0] = '\0';
    const char *sql =
        "SELECT f.sender,f.receiver,f.pcp,f.vlan_tagged,f.arrival_model,f.period_ms,"
        "f.jitter_ns,f.burst,v.vlan_id,v.vlan_name,vc.send_activity,tc.express,"
        "tc.scheduling,tc.name,tc.flow,tx.tx_offset_us,f.preempt "
        "FROM frame_flows f "
        "LEFT JOIN vlan_classifications v ON v.frame=(f.sender||' -> '||f.receiver) "
        "LEFT JOIN vlan_configs vc ON vc.vlan=v.vlan_name "
        "LEFT JOIN traffic_classes tc ON tc.flow=(f.sender||' -> '||f.receiver) "
        "LEFT JOIN tx_offset_configs tx ON tx.flow=(f.sender||' -> '||f.receiver) "
        "ORDER BY f.id;";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle, sql, -1, &st, NULL) != SQLITE_OK) {
        printf("  DB error: %s\n", sqlite3_errmsg(app->db.handle));
        return;
    }
    int count = 0;
    int any_preempt = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *send_activity = (const char *)sqlite3_column_text(st, 10);
        int tagged = sqlite3_column_int(st, 3);
        int vid;
        if (send_activity && !strcasecmp(send_activity, "Untagged")) vid = 65535;
        else if (send_activity && !strcasecmp(send_activity, "Priority-tagged")) vid = 65534;
        else if (sqlite3_column_type(st, 8) != SQLITE_NULL) vid = sqlite3_column_int(st, 8);
        else vid = tagged ? 0 : 65535;
        int p = sqlite3_column_int(st, 2);
        if (p < 0) p = 0;
        if (p > 7) p = 7;
        const char *am = (const char *)sqlite3_column_text(st, 4);
        int pm = sqlite3_column_int(st, 5);
        int jt = sqlite3_column_int(st, 6);
        int bu = sqlite3_column_int(st, 7);
        int tx = sqlite3_column_int(st, 15);
        int ex = sqlite3_column_int(st, 11) ? 1 : 0;
        const char *label = (const char *)sqlite3_column_text(st, 13);
        menu_append_int(pcp, sizeof(pcp), &lp, p);
        menu_append_int(vlan, sizeof(vlan), &lv, vid);
        menu_append_int(model, sizeof(model), &lm, menu_model_index(am));
        menu_append_int(period, sizeof(period), &lper, (long long)pm * 1000);
        menu_append_int(jitter, sizeof(jitter), &lj, jt);
        menu_append_int(burst, sizeof(burst), &lb, bu);
        menu_append_int(txoff, sizeof(txoff), &ltx, tx);
        menu_append_int(express, sizeof(express), &le, ex);
        if (ll) {
            if (ll + 1 < sizeof(labels)) labels[ll++] = '|';
        }
        for (const char *q = label ? label : ""; *q && ll + 1 < sizeof(labels); q++) {
            if (*q == '|' || *q == '"' || *q == '\\') continue;
            labels[ll++] = *q;
        }
        labels[ll] = '\0';
        if (sqlite3_column_int(st, 16)) any_preempt = 1;
        count++;
    }
    sqlite3_finalize(st);
    char *json = malloc(MENU_BUF);
    if (!json) return;
    snprintf(json, MENU_BUF,
             "{\"count\":%d,\"pcp\":[%s],\"vlan\":[%s],\"model\":[%s],"
             "\"period_us\":[%s],\"jitter_ns\":[%s],\"burst\":[%s],"
             "\"tx_offset_us\":[%s],\"express\":[%s],\"labels\":\"%s\"}",
             count, pcp, vlan, model, period, jitter, burst, txoff, express, labels);
    printf("\n  Pushing %d enriched flow(s) to cmd_flow_config...\n", count);
    menu_opcua_write_json("cmd_flow_config", json);
    free(json);
    if (any_preempt) system("sudo -n systemctl start htsn-preempt >/dev/null 2>&1");
    else system("sudo -n systemctl stop htsn-preempt >/dev/null 2>&1");
}

static void menu_push_sync_config(htsn_app *app) {
    const char *sql =
        "SELECT s.domain_number,s.gm_priority,s.sync_period_ms,f.pcp "
        "FROM sync_configs s "
        "LEFT JOIN traffic_classes tc ON tc.name=s.traffic_class "
        "LEFT JOIN frame_flows f ON (f.sender||' -> '||f.receiver)=tc.flow "
        "ORDER BY s.id LIMIT 1;";
    sqlite3_stmt *st = NULL;
    int domain = 0, prio = 128, pcp = 0, sp = 0;
    if (sqlite3_prepare_v2(app->db.handle, sql, -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            domain = sqlite3_column_int(st, 0);
            prio = sqlite3_column_int(st, 1);
            sp = sqlite3_column_int(st, 2);
            pcp = sqlite3_column_int(st, 3);
        }
        sqlite3_finalize(st);
    }
    char json[512];
    snprintf(json, sizeof(json),
             "{\"domain\":%d,\"gm_priority\":%d,\"traffic_class\":%d,\"sync_period_ms\":%d}",
             domain, prio, pcp, sp);
    printf("\n  Pushing sync config to cmd_sync_config...\n");
    menu_opcua_write_json("cmd_sync_config", json);
}
static void menu_push_base_config(htsn_app *app) {
    char tmp[64];
    int vlan_id = 0, priority = 0, traffic_class = 0, preemption = 0;
    int timesync_mode = 0, st_role = 0, st_vlan = 0, st_prio = 0;
    long long tas_cycle = 0;
    char gcl[256] = "";
    menu_setting_get(&app->db, "base.vlan_id", tmp, sizeof(tmp), "0");
    vlan_id = atoi(tmp);
    menu_setting_get(&app->db, "base.priority", tmp, sizeof(tmp), "5");
    priority = atoi(tmp);
    menu_setting_get(&app->db, "base.traffic_class", tmp, sizeof(tmp), "5");
    traffic_class = atoi(tmp);
    menu_setting_get(&app->db, "base.preemption", tmp, sizeof(tmp), "0");
    preemption = atoi(tmp);
    menu_setting_get(&app->db, "base.timesync_mode", tmp, sizeof(tmp), "0");
    timesync_mode = atoi(tmp);
    menu_setting_get(&app->db, "base.st_role", tmp, sizeof(tmp), "0");
    st_role = atoi(tmp);
    menu_setting_get(&app->db, "base.st_vlan", tmp, sizeof(tmp), "0");
    st_vlan = atoi(tmp);
    menu_setting_get(&app->db, "base.st_prio", tmp, sizeof(tmp), "0");
    st_prio = atoi(tmp);
    menu_setting_get(&app->db, "base.tas_cycle_ns", tmp, sizeof(tmp), "0");
    tas_cycle = atoll(tmp);
    menu_setting_get(&app->db, "base.gcl", gcl, sizeof(gcl), "");
    menu_clear();
    menu_banner("Endpoint base (802.1Q)",
                "Global VLAN/PCP defaults used when a flow has no VLAN classification.");
    printf("  Current values:\n");
    printf("    VLAN ID        : %d\n", vlan_id);
    printf("    PCP priority   : %d\n", priority);
    printf("    Traffic class  : %d\n", traffic_class);
    printf("    Preemption     : %d\n", preemption);
    printf("    Timesync mode  : %d (0=none 1=GM 2=slave)\n", timesync_mode);
    printf("    Stream role    : %d (0=none 1=talker 2=listener)\n", st_role);
    printf("    Stream VLAN    : %d\n", st_vlan);
    printf("    Stream PCP     : %d\n", st_prio);
    printf("    TAS cycle ns   : %lld\n", tas_cycle);
    printf("    GCL            : %s\n", gcl[0] ? gcl : "(none)");
    printf("\n  Enter new values (blank keeps current):\n");
    vlan_id = menu_read_int("VLAN ID 0-4094", vlan_id, 0, 4094);
    priority = menu_read_int("PCP priority 0-7", priority, 0, 7);
    traffic_class = menu_read_int("Traffic class 0-7", traffic_class, 0, 7);
    preemption = menu_read_int("Preemption 0-1", preemption, 0, 1);
    timesync_mode = menu_read_int("Timesync mode 0-2", timesync_mode, 0, 2);
    st_role = menu_read_int("Stream role 0-2", st_role, 0, 2);
    st_vlan = menu_read_int("Stream VLAN 0-4094", st_vlan, 0, 4094);
    st_prio = menu_read_int("Stream PCP 0-7", st_prio, 0, 7);
    tas_cycle = (long long)menu_read_int("TAS cycle ns", (int)tas_cycle, 0, 1000000000);
    menu_read_str("GCL (gate:dur gate:dur)", gcl, gcl, sizeof(gcl));
    snprintf(tmp, sizeof(tmp), "%d", vlan_id);
    menu_setting_set(&app->db, "base.vlan_id", tmp);
    snprintf(tmp, sizeof(tmp), "%d", priority);
    menu_setting_set(&app->db, "base.priority", tmp);
    snprintf(tmp, sizeof(tmp), "%d", traffic_class);
    menu_setting_set(&app->db, "base.traffic_class", tmp);
    snprintf(tmp, sizeof(tmp), "%d", preemption);
    menu_setting_set(&app->db, "base.preemption", tmp);
    snprintf(tmp, sizeof(tmp), "%d", timesync_mode);
    menu_setting_set(&app->db, "base.timesync_mode", tmp);
    snprintf(tmp, sizeof(tmp), "%d", st_role);
    menu_setting_set(&app->db, "base.st_role", tmp);
    snprintf(tmp, sizeof(tmp), "%d", st_vlan);
    menu_setting_set(&app->db, "base.st_vlan", tmp);
    snprintf(tmp, sizeof(tmp), "%d", st_prio);
    menu_setting_set(&app->db, "base.st_prio", tmp);
    snprintf(tmp, sizeof(tmp), "%lld", tas_cycle);
    menu_setting_set(&app->db, "base.tas_cycle_ns", tmp);
    menu_setting_set(&app->db, "base.gcl", gcl);
    char gs[2048] = "", dur[2048] = "";
    size_t lgs = 0, ldur = 0;
    char gtmp[512];
    htsn_strlcpy(gtmp, gcl, sizeof(gtmp));
    char *save = NULL;
    for (char *tok = strtok_r(gtmp, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
        int gate = 0;
        long long d = 0;
        if (sscanf(tok, "%d:%lld", &gate, &d) == 2) {
            menu_append_int(gs, sizeof(gs), &lgs, gate);
            menu_append_int(dur, sizeof(dur), &ldur, d);
        }
    }
    char *json = malloc(MENU_BUF);
    if (!json) return;
    snprintf(json, MENU_BUF,
             "{\"priority\":%d,\"traffic_class\":%d,\"vlan_id\":%d,\"preemption\":%d,"
             "\"timesync_mode\":%d,\"st_role\":%d,\"st_vlan\":%d,\"st_prio\":%d,"
             "\"tas_cycle_ns\":%lld,\"gcl_gs\":[%s],\"gcl_dur\":[%s]}",
             priority, traffic_class, vlan_id, preemption, timesync_mode, st_role,
             st_vlan, st_prio, tas_cycle, gs, dur);
    printf("\n  Applying endpoint base config to cmd_tsn_config...\n");
    menu_opcua_write_json("cmd_tsn_config", json);
    free(json);
    menu_pause();
}

static void menu_gen_routing(htsn_app *app) {
    menu_db_exec(&app->db, "DELETE FROM routings;");
    sqlite3_stmt *sel = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(app->db.handle,
        "SELECT sender,receiver FROM frame_flows WHERE sender!='' OR receiver!='';",
        -1, &sel, NULL) == SQLITE_OK) {
        while (sqlite3_step(sel) == SQLITE_ROW) {
            const char *s = (const char *)sqlite3_column_text(sel, 0);
            const char *r = (const char *)sqlite3_column_text(sel, 1);
            char flow[1024], path[1024];
            snprintf(flow, sizeof(flow), "%s -> %s", s ? s : "", r ? r : "");
            snprintf(path, sizeof(path), "%s -> RPi -> %s", s ? s : "", r ? r : "");
            sqlite3_stmt *ins = NULL;
            if (sqlite3_prepare_v2(app->db.handle,
                "INSERT INTO routings(flow,path) VALUES(?,?);", -1, &ins, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ins, 1, flow, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(ins, 2, path, -1, SQLITE_TRANSIENT);
                sqlite3_step(ins);
                sqlite3_finalize(ins);
                n++;
            }
        }
        sqlite3_finalize(sel);
    }
    printf("\n  Created %d routing(s).\n", n);
}

static void menu_gen_streams(htsn_app *app) {
    menu_db_exec(&app->db, "DELETE FROM ptp_streams;");
    sqlite3_stmt *sel = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(app->db.handle,
        "SELECT name,domain_number,sync_client FROM sync_configs ORDER BY id;",
        -1, &sel, NULL) == SQLITE_OK) {
        while (sqlite3_step(sel) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(sel, 0);
            int domain = sqlite3_column_int(sel, 1);
            const char *client = (const char *)sqlite3_column_text(sel, 2);
            char chain[512];
            snprintf(chain, sizeof(chain), "RPi(GM) -> %s", client ? client : "STM32");
            sqlite3_stmt *ins = NULL;
            if (sqlite3_prepare_v2(app->db.handle,
                "INSERT INTO ptp_streams(name,chain,domain,messages) VALUES(?,?,?,?);",
                -1, &ins, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ins, 1, name ? name : "sync", -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(ins, 2, chain, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(ins, 3, domain);
                sqlite3_bind_text(ins, 4, "Announce, Sync, Follow_Up, Delay_Req, Delay_Resp",
                                  -1, SQLITE_TRANSIENT);
                sqlite3_step(ins);
                sqlite3_finalize(ins);
                n++;
            }
        }
        sqlite3_finalize(sel);
    }
    printf("\n  Generated %d gPTP stream(s).\n", n);
}

static void menu_gen_report(htsn_app *app) {
    int n_flows = menu_db_count(&app->db, "frame_flows");
    int n_classes = menu_db_count(&app->db, "traffic_classes");
    int n_vlan = menu_db_count(&app->db, "vlan_classifications");
    int n_vcfg = menu_db_count(&app->db, "vlan_configs");
    int n_tx = menu_db_count(&app->db, "tx_offset_configs");
    int n_sync = menu_db_count(&app->db, "sync_configs");
    int n_route = menu_db_count(&app->db, "routings");
    int complete = n_flows && n_classes && n_vlan && n_vcfg && n_tx && n_sync && n_route;
    menu_clear();
    menu_banner("Generate Network Configuration",
                "Checks the model, picks mechanisms and writes a Configuration Report.");
    printf("\n  Flows=%d TrafficClasses=%d VLANClassifications=%d VLANConfigs=%d\n",
           n_flows, n_classes, n_vlan, n_vcfg);
    printf("  TxOffsets=%d SyncConfigs=%d Routings=%d\n", n_tx, n_sync, n_route);
    printf("  Model complete: %s\n", complete ? "YES" : "NO");
    if (!complete) {
        printf("  Missing:");
        if (!n_flows) printf(" FrameFlows");
        if (!n_classes) printf(" TrafficClasses");
        if (!n_vlan) printf(" VLANClassifications");
        if (!n_vcfg) printf(" VLANConfigs");
        if (!n_tx) printf(" TxOffsetConfigs");
        if (!n_sync) printf(" SyncConfigs");
        if (!n_route) printf(" Routings");
        printf("\n");
    }
    int cls = menu_read_choice("Traffic classification", "User|Default", "User");
    int cbs = menu_read_bool("CBS (credit-based shaping)", 0);
    int preempt = menu_read_bool("Preemption", 1);
    int tas = menu_read_bool("TAS", 1);
    char mechs[128] = "";
    size_t mp = 0;
    if (cbs) mp += (size_t)snprintf(mechs + mp, sizeof(mechs) - mp, "%sCBS", mp ? ", " : "");
    if (preempt) mp += (size_t)snprintf(mechs + mp, sizeof(mechs) - mp, "%sPreemption", mp ? ", " : "");
    if (tas) mp += (size_t)snprintf(mechs + mp, sizeof(mechs) - mp, "%sTAS", mp ? ", " : "");
    if (!mp) htsn_strlcpy(mechs, "none", sizeof(mechs));
    char sched[2048] = "";
    size_t sp = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle,
        "SELECT name FROM traffic_classes ORDER BY id;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(st, 0);
            if (!name || !name[0]) continue;
            int idx = menu_read_choice(name, "Critical|FIFO|Best Effort", "Critical");
            const char *vals[] = {"Critical", "FIFO", "Best Effort"};
            sp += (size_t)snprintf(sched + sp, sizeof(sched) - sp, "%s%s=%s",
                                   sp ? ", " : "", name, vals[idx]);
        }
        sqlite3_finalize(st);
    }
    if (!sp) htsn_strlcpy(sched, "(default)", sizeof(sched));
    char report[4096];
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char ts[64];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    snprintf(report, sizeof(report),
             "CONFIGURATION REPORT  %s\n"
             "Model complete: %s\n"
             "Flows=%d TrafficClasses=%d VLANClassifications=%d VLANConfigs=%d "
             "TxOffsets=%d SyncConfigs=%d Routings=%d\n"
             "Traffic classification: %s\n"
             "TSN mechanisms: %s\n"
             "Scheduling: %s\n\n"
             "Note: CBS and TAS are not HW-enforced on the F767 MAC (no credit shaper / gate "
             "engine) - carried as configuration. Preemption + PCP/VLAN/express/tx-offset are "
             "applied on the wire.",
             ts, complete ? "YES" : "NO", n_flows, n_classes, n_vlan, n_vcfg,
             n_tx, n_sync, n_route,
             cls == 0 ? "User Classification and Priorities" : "Default (best-effort)",
             mechs, sched);
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(app->db.handle,
        "INSERT INTO config_reports(complete,mechanisms,classification,scheduling,report)"
        " VALUES(?,?,?,?,?);", -1, &ins, NULL) == SQLITE_OK) {
        sqlite3_bind_int(ins, 1, complete ? 1 : 0);
        sqlite3_bind_text(ins, 2, mechs, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins, 3, cls == 0 ? "user" : "default", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins, 4, sched, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins, 5, report, -1, SQLITE_TRANSIENT);
        sqlite3_step(ins);
        sqlite3_finalize(ins);
    }
    printf("\n  Configuration report generated.\n");
    menu_pause();
}

static htsn_device_kind menu_kind_from_index(int idx) {
    switch (idx) {
    case 0: return HTSN_DEVICE_KIND_ESP32;
    case 1: return HTSN_DEVICE_KIND_STM32;
    case 2: return HTSN_DEVICE_KIND_CAMERA;
    case 3: return HTSN_DEVICE_KIND_LINUX;
    case 4: return HTSN_DEVICE_KIND_PC;
    case 5: return HTSN_DEVICE_KIND_OTHER;
    case 6: return HTSN_DEVICE_KIND_TSN_ENDPOINT;
    case 7: return HTSN_DEVICE_KIND_RASPBERRYPI;
    default: return HTSN_DEVICE_KIND_UNKNOWN;
    }
}

static int menu_kind_index(htsn_device_kind kind) {
    switch (kind) {
    case HTSN_DEVICE_KIND_ESP32: return 0;
    case HTSN_DEVICE_KIND_STM32: return 1;
    case HTSN_DEVICE_KIND_CAMERA: return 2;
    case HTSN_DEVICE_KIND_LINUX: return 3;
    case HTSN_DEVICE_KIND_PC: return 4;
    case HTSN_DEVICE_KIND_OTHER: return 5;
    case HTSN_DEVICE_KIND_TSN_ENDPOINT: return 6;
    case HTSN_DEVICE_KIND_RASPBERRYPI: return 7;
    default: return 0;
    }
}

static const char *menu_kind_name(int idx) {
    static const char *names[] = {
        "esp32", "stm32", "camera", "linux", "pc", "other", "tsn-endpoint", "raspberrypi"
    };
    if (idx < 0 || idx > 7) idx = 0;
    return names[idx];
}

static void menu_device_update_usb(htsn_app *app, const char *id, const char *usb) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle, "UPDATE devices SET usb=? WHERE id=?;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, usb ? usb : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, id, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

static void menu_device_usb(htsn_app *app, const char *id, char *out, size_t cap) {
    out[0] = '\0';
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle, "SELECT usb FROM devices WHERE id=?;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *v = sqlite3_column_text(st, 0);
            if (v) htsn_strlcpy(out, (const char *)v, cap);
        }
        sqlite3_finalize(st);
    }
}

static void menu_device_print_cb(const htsn_device *d, void *ud) {
    int *n = (int *)ud;
    (*n)++;
    printf("  %-3d %-18s %-20s %-15s %-12s %-8s %-10s %s\n",
           *n, d->id, d->name, d->ip[0] ? d->ip : "-", htsn_device_kind_str(d->kind),
           d->status == HTSN_DEVICE_ONLINE ? "online" : "offline",
           d->firmware[0] ? d->firmware : "-", d->domain[0] ? d->domain : "default");
}

static void menu_device_add_edit(htsn_app *app, int edit) {
    char id[HTSN_MAX_STR] = "";
    if (edit) {
        menu_read_str("Device ID", "", id, sizeof(id));
        if (!id[0]) return;
        const htsn_device *old = htsn_device_manager_get(app->devices, id);
        if (!old) {
            printf("  Device not found.\n");
            menu_pause();
            return;
        }
        char name[HTSN_MAX_STR], ip[64], mac[64], fw[64], domain[HTSN_MAX_STR], usb[64];
        htsn_strlcpy(name, old->name, sizeof(name));
        htsn_strlcpy(ip, old->ip, sizeof(ip));
        htsn_strlcpy(mac, old->mac, sizeof(mac));
        htsn_strlcpy(fw, old->firmware, sizeof(fw));
        htsn_strlcpy(domain, old->domain[0] ? old->domain : "default", sizeof(domain));
        menu_device_usb(app, id, usb, sizeof(usb));
        int kindidx = menu_kind_index(old->kind);
        menu_read_str("Name", name, name, sizeof(name));
        menu_read_str("IP address", ip, ip, sizeof(ip));
        menu_read_str("MAC", mac, mac, sizeof(mac));
        menu_read_str("USB port", usb, usb, sizeof(usb));
        menu_read_str("Firmware", fw, fw, sizeof(fw));
        menu_read_str("Domain", domain, domain, sizeof(domain));
        int newkind = menu_read_choice("Kind",
            "esp32|stm32|camera|linux|pc|other|tsn-endpoint|raspberrypi", menu_kind_name(kindidx));
        int status = menu_read_choice("Status", "online|offline|error",
                                      old->status == HTSN_DEVICE_ONLINE ? "online" :
                                      old->status == HTSN_DEVICE_ERROR ? "error" : "offline");
        htsn_device d = *old;
        htsn_strlcpy(d.name, name, sizeof(d.name));
        htsn_strlcpy(d.ip, ip, sizeof(d.ip));
        htsn_strlcpy(d.mac, mac, sizeof(d.mac));
        htsn_strlcpy(d.firmware, fw, sizeof(d.firmware));
        htsn_strlcpy(d.domain, domain, sizeof(d.domain));
        d.kind = menu_kind_from_index(newkind);
        d.status = status == 0 ? HTSN_DEVICE_ONLINE : status == 2 ? HTSN_DEVICE_ERROR : HTSN_DEVICE_OFFLINE;
        htsn_device_manager_upsert(app->devices, &d);
        menu_device_update_usb(app, id, usb);
        printf("  Device updated.\n");
    } else {
        menu_read_str("Device ID", "esp32-01", id, sizeof(id));
        if (!id[0]) return;
        char name[HTSN_MAX_STR] = "", ip[64] = "192.168.0.100", mac[64] = "";
        char fw[64] = "", domain[HTSN_MAX_STR] = "default", usb[64] = "";
        menu_read_str("Name", id, name, sizeof(name));
        menu_read_str("IP address", ip, ip, sizeof(ip));
        menu_read_str("MAC", "", mac, sizeof(mac));
        menu_read_str("USB port", "", usb, sizeof(usb));
        menu_read_str("Firmware", "", fw, sizeof(fw));
        menu_read_str("Domain", "default", domain, sizeof(domain));
        int kindidx = menu_read_choice("Kind",
            "esp32|stm32|camera|linux|pc|other|tsn-endpoint|raspberrypi", "esp32");
        int status = menu_read_choice("Status", "online|offline|error", "online");
        htsn_device d;
        memset(&d, 0, sizeof(d));
        htsn_strlcpy(d.id, id, sizeof(d.id));
        htsn_strlcpy(d.name, name, sizeof(d.name));
        htsn_strlcpy(d.ip, ip, sizeof(d.ip));
        htsn_strlcpy(d.mac, mac, sizeof(d.mac));
        htsn_strlcpy(d.firmware, fw, sizeof(d.firmware));
        htsn_strlcpy(d.domain, domain, sizeof(d.domain));
        d.kind = menu_kind_from_index(kindidx);
        d.status = status == 0 ? HTSN_DEVICE_ONLINE : status == 2 ? HTSN_DEVICE_ERROR : HTSN_DEVICE_OFFLINE;
        d.last_seen = time(NULL);
        htsn_device_manager_upsert(app->devices, &d);
        menu_device_update_usb(app, id, usb);
        printf("  Device saved.\n");
    }
    menu_pause();
}

static void menu_devices(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Devices", "Device list, add/edit/remove, ping, snapshots and firmware status.");
        printf("\n  %-3s %-18s %-20s %-15s %-12s %-8s %-10s %s\n",
               "#", "ID", "NAME", "IP", "KIND", "STATUS", "FIRMWARE", "DOMAIN");
        int n = 0;
        htsn_device_manager_for_each(app->devices, menu_device_print_cb, &n);
        if (!n) printf("  (no devices - choose 1 to add)\n");
        printf("\n  1) Add device\n");
        printf("  2) Edit device\n");
        printf("  3) Remove device\n");
        printf("  4) Ping device\n");
        printf("  5) Save config snapshot\n");
        printf("  6) Show config versions\n");
        printf("  7) Roll back config version\n");
        printf("  8) Reload/discover devices\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 8);
        if (ch == 0) break;
        if (ch == 1) menu_device_add_edit(app, 0);
        else if (ch == 2) menu_device_add_edit(app, 1);
        else if (ch == 3) {
            char id[HTSN_MAX_STR];
            menu_read_str("Device ID", "", id, sizeof(id));
            if (id[0] && menu_confirm("Remove device?", 0)) {
                if (htsn_device_manager_remove(app->devices, id) == HTSN_OK)
                    printf("  Device removed.\n");
                else
                    printf("  Device not found.\n");
                menu_pause();
            }
        } else if (ch == 4) {
            char id[HTSN_MAX_STR];
            menu_read_str("Device ID", "", id, sizeof(id));
            if (!id[0]) continue;
            const htsn_device *d = htsn_device_manager_get(app->devices, id);
            if (!d) {
                printf("  Device not found.\n");
                menu_pause();
                continue;
            }
            if (d->kind == HTSN_DEVICE_KIND_CAMERA || strstr(id, "cam")) {
                printf("  Camera endpoints: http://%s/last.jpg  http://%s/stream\n",
                       d->ip[0] ? d->ip : "IP", d->ip[0] ? d->ip : "IP");
                char cmd[512];
                snprintf(cmd, sizeof(cmd),
                         "curl -fsS -m 3 -o /dev/null -w 'HTTP %%{http_code}\\n' 'http://%s/last.jpg' 2>/dev/null",
                         d->ip);
                int rc = system(cmd);
                if (rc != 0) printf("  Camera not reachable.\n");
            } else {
                char topic[512], payload[512];
                snprintf(topic, sizeof(topic), "tsn/cmd/%s/ping", id);
                snprintf(payload, sizeof(payload), "{\"id\":\"%s\"}", id);
                menu_publish(app, topic, payload);
            }
            menu_pause();
        } else if (ch == 5) {
            char name[HTSN_MAX_STR];
            char def[64];
            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);
            strftime(def, sizeof(def), "snapshot-%Y%m%d-%H%M%S", &tmv);
            menu_read_str("Snapshot name", def, name, sizeof(name));
            if (htsn_cfg_ver_snapshot(app->cfgver, name, "") == HTSN_OK)
                printf("  Snapshot saved.\n");
            else
                printf("  Snapshot failed.\n");
            menu_pause();
        } else if (ch == 6) {
            menu_print_table(&app->db, "Config versions",
                "SELECT id,name,device_id AS device,datetime(created_at,'unixepoch') AS created "
                "FROM config_versions ORDER BY id DESC LIMIT 30;", "(no versions)");
            menu_pause();
        } else if (ch == 7) {
            int id = menu_read_int("Version ID", 0, 0, 1000000);
            if (id > 0) {
                if (htsn_cfg_ver_rollback(app->cfgver, id) == HTSN_OK) {
                    htsn_device_manager_restore(app->devices);
                    printf("  Rolled back to version %d.\n", id);
                } else {
                    printf("  Rollback failed.\n");
                }
                menu_pause();
            }
        } else if (ch == 8) {
            htsn_device_manager_restore(app->devices);
            htsn_device_manager_discover_once(app->devices);
            printf("  Devices reloaded.\n");
            menu_pause();
        }
    }
}

static void menu_overview(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Overview / Live", "OPC UA telemetry, sensors and MQTT feed.");
        printf("\n  DB: %s   MQTT: %s:%d   Devices: %zu\n",
               app->config.db_path, app->config.mqtt_host, app->config.mqtt_port,
               htsn_device_manager_count(app->devices));
        printf("\n  --- OPC UA live telemetry ---\n");
        menu_opcua_read();
        menu_print_table(&app->db, "Latest sensors",
            "SELECT device_id,sensor_id,name,value,unit,last_update "
            "FROM sensors ORDER BY last_update DESC LIMIT 15;", "(no sensors)");
        menu_print_table(&app->db, "Latest PTP reports",
            "SELECT device_id,offset_ns,jitter_ns,status,datetime(ts,'unixepoch') AS ts "
            "FROM timesync_reports ORDER BY id DESC LIMIT 8;", "(no reports)");
        printf("\n  1) Refresh\n");
        printf("  2) Listen to MQTT tsn/# for 5s\n");
        printf("  3) Preemption demo on/off\n");
        printf("  4) Open Wireshark (VNC)\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 4);
        if (ch == 0) break;
        if (ch == 2) {
            menu_mqtt_listen(app, "tsn/#", 5);
            menu_pause();
        } else if (ch == 3) {
            printf("\n  htsn-preempt state: ");
            fflush(stdout);
            system("systemctl is-active htsn-preempt 2>/dev/null || echo unknown");
            int on = menu_read_bool("Enable preemption demo", 1);
            if (on) system("sudo -n systemctl start htsn-preempt");
            else system("sudo -n systemctl stop htsn-preempt");
            menu_pause();
        } else if (ch == 4) {
            const char *script = getenv("HTSN_WIRESHARK_SCRIPT");
            if (!script || !script[0]) script = "/home/htsn/vnc-wireshark/launch-wireshark.sh";
            if (access(script, X_OK) == 0) system(script);
            else printf("  Launch script not found: %s\n", script);
            printf("  VNC: http://<rpi-ip>:6080/vnc.html?autoconnect=true\n");
            menu_pause();
        }
    }
}

static void menu_deploy_collect(const htsn_device *d, void *ud) {
    htsn_app *app = (htsn_app *)ud;
    char topic[512], payload[512];
    snprintf(topic, sizeof(topic), "tsn/cmd/%s/apply", d->id);
    snprintf(payload, sizeof(payload), "{\"device_id\":\"%s\"}", d->id);
    htsn_error e = htsn_mqtt_client_publish(app->mqtt, topic, payload);
    printf("  %s %s\n", e == HTSN_OK ? "published" : "failed:", topic);
}

static void menu_deploy_all(htsn_app *app) {
    if (!app->mqtt) {
        printf("  MQTT is not connected.\n");
        return;
    }
    htsn_device_manager_for_each(app->devices, menu_deploy_collect, app);
}

static void menu_deploy(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Deploy & Apply",
                    "Endpoint base 802.1Q config, applied state and deploy to all devices.");
        printf("\n  Endpoint base values are stored in settings and pushed to cmd_tsn_config.\n");
        printf("  Deploy publishes tsn/cmd/<id>/apply to every device over MQTT.\n");
        printf("\n  1) Configure endpoint base (802.1Q)\n");
        printf("  2) Show applied state (OPC UA)\n");
        printf("  3) Deploy to all devices\n");
        printf("  4) Show saved TSN model summary\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 4);
        if (ch == 0) break;
        if (ch == 1) menu_push_base_config(app);
        else if (ch == 2) {
            printf("\n  --- Applied state ---\n");
            menu_opcua_read();
            menu_pause();
        } else if (ch == 3) {
            menu_deploy_all(app);
            menu_pause();
        } else if (ch == 4) {
            menu_print_table(&app->db, "Saved TSN model",
                "SELECT 'frame_flows' AS table_name, COUNT(*) AS rows FROM frame_flows "
                "UNION ALL SELECT 'traffic_classes',COUNT(*) FROM traffic_classes "
                "UNION ALL SELECT 'vlan_classifications',COUNT(*) FROM vlan_classifications "
                "UNION ALL SELECT 'vlan_configs',COUNT(*) FROM vlan_configs "
                "UNION ALL SELECT 'tx_offset_configs',COUNT(*) FROM tx_offset_configs "
                "UNION ALL SELECT 'sync_configs',COUNT(*) FROM sync_configs "
                "UNION ALL SELECT 'routings',COUNT(*) FROM routings;", "(empty)");
            menu_pause();
        }
    }
}

static void menu_ptp(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("PTP / gPTP settings",
                    "SyncConfigs 802.1AS-Rev table. Blank input keeps the displayed default.");
        menu_print_table(&app->db, "SyncConfigs",
            "SELECT name,traffic_class,sync_client,delay_mechanism,peer_delay,"
            "domain_number,gm_priority,clock_class,clock_accuracy,sync_period_ms,"
            "announce_interval_ms,delay_req_interval_ms FROM sync_configs ORDER BY id;",
            "(no SyncConfigs)");
        printf("\n  1) Edit PTP settings table\n");
        printf("  2) Push sync config to endpoint (cmd_sync_config)\n");
        printf("  3) Generate gPTP streams\n");
        printf("  4) Show generated gPTP streams\n");
        printf("  5) Show PTP metrics (last 5 min)\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 5);
        if (ch == 0) break;
        if (ch == 1) menu_table_editor(app, &SPEC_SYNC);
        else if (ch == 2) { menu_push_sync_config(app); menu_pause(); }
        else if (ch == 3) { menu_gen_streams(app); menu_pause(); }
        else if (ch == 4) {
            menu_print_table(&app->db, "gPTP streams",
                "SELECT name,chain,domain,messages FROM ptp_streams ORDER BY id;",
                "(none - choose 3)");
            menu_pause();
        } else if (ch == 5) {
            menu_print_table(&app->db, "PTP metrics",
                "SELECT device_id,AVG(offset_ns) AS avg_offset_ns,MAX(jitter_ns) AS max_jitter_ns,"
                "COUNT(*) AS samples FROM timesync_reports "
                "WHERE ts > strftime('%s','now','-300 seconds') GROUP BY device_id;",
                "(no recent reports)");
            menu_pause();
        }
    }
}
static void menu_classifications(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("TrafficClassifications 802.1Q",
                    "Traffic classes and VLAN classifications share this Node-RED tab.");
        printf("\n  1) Edit TrafficClasses\n");
        printf("  2) Edit VLANClassifications\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 2);
        if (g_eof || ch == 0) break;
        if (ch == 1) menu_table_editor(app, &SPEC_TRAFFIC_CLASSES);
        else if (ch == 2) menu_table_editor(app, &SPEC_VLAN_CLASSES);
    }
}

static void menu_topology(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Topology & Routing", "Flows are routed Sender -> RPi hub -> Receiver.");
        printf("\n  Devices:\n");
        char **res = NULL;
        int nrow = 0, ncol = 0;
        char *err = NULL;
        if (sqlite3_get_table(app->db.handle,
            "SELECT COALESCE(name,id) AS node,kind FROM devices ORDER BY node;",
            &res, &nrow, &ncol, &err) == SQLITE_OK) {
            for (int r = 0; r < nrow; r++)
                printf("    %s (%s)\n", res[(r + 1) * ncol], res[(r + 1) * ncol + 1]);
            sqlite3_free_table(res);
        } else {
            sqlite3_free(err);
        }
        menu_print_table(&app->db, "Flows",
            "SELECT sender,receiver,pcp,arrival_model,period_ms FROM frame_flows ORDER BY id;",
            "(no frame flows)");
        menu_print_table(&app->db, "Routings",
            "SELECT flow,path FROM routings ORDER BY id;",
            "(no routings - choose 1 to create)");
        printf("\n  1) Create routings from FrameFlows\n");
        printf("  2) Show saved routings\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 2);
        if (ch == 0) break;
        if (ch == 1) { menu_gen_routing(app); menu_pause(); }
        else if (ch == 2) {
            menu_print_table(&app->db, "Routings",
                "SELECT flow,path,datetime(created_at,'unixepoch') AS created FROM routings ORDER BY id;",
                "(no routings)");
            menu_pause();
        }
    }
}

static void menu_netcfg(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Generate Network Configuration",
                    "Model completeness, report generation and latest report.");
        menu_print_table(&app->db, "Model stats",
            "SELECT 'frame_flows' AS table_name, COUNT(*) AS rows FROM frame_flows "
            "UNION ALL SELECT 'traffic_classes',COUNT(*) FROM traffic_classes "
            "UNION ALL SELECT 'vlan_classifications',COUNT(*) FROM vlan_classifications "
            "UNION ALL SELECT 'vlan_configs',COUNT(*) FROM vlan_configs "
            "UNION ALL SELECT 'tx_offset_configs',COUNT(*) FROM tx_offset_configs "
            "UNION ALL SELECT 'sync_configs',COUNT(*) FROM sync_configs "
            "UNION ALL SELECT 'routings',COUNT(*) FROM routings;", "(empty)");
        menu_print_table(&app->db, "Latest report",
            "SELECT datetime(created_at,'unixepoch') AS created,report "
            "FROM config_reports ORDER BY id DESC LIMIT 1;", "(none yet)");
        printf("\n  1) Generate configuration report\n");
        printf("  2) Show latest report\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 2);
        if (ch == 0) break;
        if (ch == 1) menu_gen_report(app);
        else if (ch == 2) {
            menu_print_table(&app->db, "Configuration report",
                "SELECT report FROM config_reports ORDER BY id DESC LIMIT 1;",
                "(none yet)");
            menu_pause();
        }
    }
}

static void menu_vswitch(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Virtual TSN Switch", "Software switch inside the RPi (isolated namespace).");
        menu_print_table(&app->db, "Switch status",
            "SELECT name,value FROM vswitch_status ORDER BY name;", "(no status rows)");
        menu_print_table(&app->db, "Saved ports",
            "SELECT port,pvid,allowed,pcpmap,cbs_kbps,preempt FROM vswitch_ports ORDER BY id;",
            "(no ports)");
        printf("\n  1) Edit switch ports\n");
        printf("  2) Show switch status\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 2);
        if (ch == 0) break;
        if (ch == 1) menu_table_editor(app, &SPEC_VSWITCH);
        else if (ch == 2) {
            menu_print_table(&app->db, "Switch status",
                "SELECT name,value FROM vswitch_status ORDER BY name;", "(no status rows)");
            menu_pause();
        }
    }
}

static void menu_endpoint(htsn_app *app) {
    (void)app;
    for (;;) {
        menu_clear();
        menu_banner("Endpoint commands", "Actuator control over OPC UA (htsn_opcua_cli).");
        printf("\n  1) Set servo angle (0-180)\n");
        printf("  2) Set relay on/off\n");
        printf("  3) Beep (ms)\n");
        printf("  4) Trigger sonar\n");
        printf("  5) Reboot endpoint\n");
        printf("  6) Read current telemetry\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 6);
        if (ch == 0) break;
        if (ch == 1) {
            int v = menu_read_int("Servo angle", 90, 0, 180);
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%d", v);
            menu_opcua_write("cmd_servo_angle", tmp);
            menu_pause();
        } else if (ch == 2) {
            int on = menu_read_bool("Relay on", 1);
            menu_opcua_write("cmd_relay_on", on ? "1" : "0");
            menu_pause();
        } else if (ch == 3) {
            int ms = menu_read_int("Beep duration ms", 500, 1, 60000);
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%d", ms);
            menu_opcua_write("cmd_beep_ms", tmp);
            menu_pause();
        } else if (ch == 4) {
            menu_opcua_write("cmd_sonar_trigger", "1");
            menu_pause();
        } else if (ch == 5) {
            if (menu_confirm("Reboot the TSN endpoint?", 0)) {
                menu_opcua_write("cmd_reboot", "1");
            }
            menu_pause();
        } else if (ch == 6) {
            printf("\n  --- Telemetry ---\n");
            menu_opcua_read();
            menu_pause();
        }
    }
}

static void menu_monitor(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Monitor", "Events, link metrics, PTP metrics, sensors and recordings.");
        printf("\n  1) Show events (trace_log)\n");
        printf("  2) Clear events\n");
        printf("  3) Show latency metrics (last 5 min)\n");
        printf("  4) Show PTP metrics (last 5 min)\n");
        printf("  5) Show sensors\n");
        printf("  6) Show recordings\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 6);
        if (ch == 0) break;
        if (ch == 1) {
            menu_print_table(&app->db, "Events",
                "SELECT datetime(ts,'unixepoch') AS ts,type,source,line "
                "FROM trace_log ORDER BY id DESC LIMIT 100;", "(no events)");
            menu_pause();
        } else if (ch == 2) {
            if (menu_confirm("Clear all events?", 0)) {
                menu_db_exec(&app->db, "DELETE FROM trace_log;");
                printf("  Cleared.\n");
            }
            menu_pause();
        } else if (ch == 3) {
            menu_print_table(&app->db, "Latency metrics",
                "SELECT device_id,AVG(latency_ms) AS avg_ms,MAX(latency_ms) AS max_ms,"
                "COUNT(*) AS samples FROM latency_log "
                "WHERE ts > strftime('%s','now','-300 seconds') GROUP BY device_id;",
                "(no recent samples)");
            menu_pause();
        } else if (ch == 4) {
            menu_print_table(&app->db, "PTP metrics",
                "SELECT device_id,AVG(offset_ns) AS avg_offset_ns,MAX(jitter_ns) AS max_jitter_ns,"
                "COUNT(*) AS samples FROM timesync_reports "
                "WHERE ts > strftime('%s','now','-300 seconds') GROUP BY device_id;",
                "(no recent reports)");
            menu_pause();
        } else if (ch == 5) {
            menu_print_table(&app->db, "Sensors",
                "SELECT device_id,sensor_id,name,value,unit,healthy,last_update "
                "FROM sensors ORDER BY device_id,sensor_id;", "(no sensors)");
            menu_pause();
        } else if (ch == 6) {
            menu_print_table(&app->db, "Recordings",
                "SELECT device_id,path,datetime(recorded_at,'unixepoch') AS recorded,detections "
                "FROM recordings ORDER BY recorded_at DESC LIMIT 30;", "(no recordings)");
            menu_pause();
        }
    }
}

static unsigned long menu_crc32_file(const char *path, long *size_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned long crc = 0xffffffffUL;
    unsigned char buf[8192];
    size_t n;
    long total = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        total += (long)n;
        for (size_t i = 0; i < n; i++) {
            crc ^= buf[i];
            for (int k = 0; k < 8; k++)
                crc = (crc >> 1) ^ (0xedb88320UL & (unsigned long)(-(long)(crc & 1)));
        }
    }
    fclose(f);
    if (size_out) *size_out = total;
    return (crc ^ 0xffffffffUL) & 0xffffffffUL;
}

static void menu_copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return; }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
}

static void menu_firmware_upload(htsn_app *app) {
    char path[PATH_MAX];
    menu_read_str("Firmware file path", "", path, sizeof(path));
    if (!path[0] || access(path, R_OK) != 0) {
        printf("  File not readable.\n");
        menu_pause();
        return;
    }
    long size = 0;
    unsigned long crc = menu_crc32_file(path, &size);
    char base[256];
    const char *slash = strrchr(path, '/');
    htsn_strlcpy(base, slash ? slash + 1 : path, sizeof(base));
    char ver[64] = "";
    for (const char *p = base; *p; p++) {
        int a, b, c;
        if (sscanf(p, "%d.%d.%d", &a, &b, &c) == 3) {
            snprintf(ver, sizeof(ver), "%d.%d.%d", a, b, c);
            break;
        }
    }
    menu_read_str("Version", ver[0] ? ver : "1.0.0", ver, sizeof(ver));
    int kind = menu_read_choice("Target kind",
        "esp32|stm32|camera|tsn-endpoint|any", "esp32");
    int kinds[] = {0, 1, 5, 6, -1};
    char fwdir[PATH_MAX];
    const char *env = getenv("HTSN_FW_DIR");
    if (env && env[0]) htsn_strlcpy(fwdir, env, sizeof(fwdir));
    else htsn_strlcpy(fwdir, "build/fw", sizeof(fwdir));
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", fwdir);
    system(cmd);
    char dst[PATH_MAX * 2];
    snprintf(dst, sizeof(dst), "%s/%s", fwdir, base);
    menu_copy_file(path, dst);
    char crchex[16];
    snprintf(crchex, sizeof(crchex), "%08lx", crc);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle,
        "INSERT OR REPLACE INTO firmware(file,version,size,crc32,kind,uploaded_at)"
        " VALUES(?,?,?,?,?,?);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, base, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, ver, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)size);
        sqlite3_bind_text(st, 4, crchex, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 5, kinds[kind]);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)time(NULL));
        sqlite3_step(st);
        sqlite3_finalize(st);
        printf("  Firmware uploaded: %s (%ld bytes, crc32=%s, target=%s)\n",
               base, size, crchex,
               (char *[]){"esp32", "stm32", "camera", "tsn-endpoint", "any"}[kind]);
    } else {
        printf("  DB error: %s\n", sqlite3_errmsg(app->db.handle));
    }
    menu_pause();
}

static void menu_firmware_flash(htsn_app *app) {
    char files[64][256];
    char versions[64][64];
    char crcs[64][16];
    int n = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle,
        "SELECT file,version,crc32 FROM firmware ORDER BY uploaded_at DESC;",
        -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW && n < 64) {
            const char *f = (const char *)sqlite3_column_text(st, 0);
            const char *v = (const char *)sqlite3_column_text(st, 1);
            const char *c = (const char *)sqlite3_column_text(st, 2);
            htsn_strlcpy(files[n], f ? f : "", sizeof(files[n]));
            htsn_strlcpy(versions[n], v ? v : "", sizeof(versions[n]));
            htsn_strlcpy(crcs[n], c ? c : "", sizeof(crcs[n]));
            n++;
        }
        sqlite3_finalize(st);
    }
    if (n == 0) {
        printf("  No firmware images uploaded.\n");
        menu_pause();
        return;
    }
    printf("\n  Firmware images:\n");
    for (int i = 0; i < n; i++)
        printf("    %d) %s  version=%s crc=%s\n", i + 1, files[i], versions[i], crcs[i]);
    int pick = menu_read_int("Image", 1, 1, n) - 1;
    char dev[HTSN_MAX_STR];
    menu_read_str("Device ID to flash", "esp32-01", dev, sizeof(dev));
    if (!dev[0]) return;
    char host[256];
    const char *env = getenv("HTSN_FW_HOST");
    htsn_strlcpy(host, (env && env[0]) ? env : "192.168.0.183:8000", sizeof(host));
    char url[2048];
    snprintf(url, sizeof(url), "http://%s/fw/%s", host, files[pick]);
    char payload[4096];
    snprintf(payload, sizeof(payload),
             "{\"url\":\"%s\",\"crc32\":\"%s\",\"version\":\"%s\"}",
             url, crcs[pick], versions[pick]);
    char topic[512];
    snprintf(topic, sizeof(topic), "tsn/cmd/%s/ota", dev);
    printf("\n  OTA: %s -> %s\n", files[pick], dev);
    menu_publish(app, topic, payload);
    menu_pause();
}

static void menu_firmware(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Firmware", "Firmware images, upload and OTA flash.");
        menu_print_table(&app->db, "Firmware images",
            "SELECT file,version,size,crc32,kind,datetime(uploaded_at,'unixepoch') AS uploaded "
            "FROM firmware ORDER BY uploaded_at DESC;", "(no firmware)");
        printf("\n  1) Upload firmware\n");
        printf("  2) Flash / OTA device\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 2);
        if (ch == 0) break;
        if (ch == 1) menu_firmware_upload(app);
        else if (ch == 2) menu_firmware_flash(app);
    }
}
static int menu_json_extract(const char *json, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && *p != ':') p++;
    if (*p == ':') p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return 0;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[n++] = '\n'; break;
            case 'r': out[n++] = '\r'; break;
            case 't': out[n++] = '\t'; break;
            case '"': out[n++] = '"'; break;
            case '\\': out[n++] = '\\'; break;
            default: out[n++] = *p; break;
            }
            p++;
        } else {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return 1;
}

static void menu_ai_chat(htsn_app *app) {
    char url[512];
    menu_setting_get(&app->db, "llm_url", url, sizeof(url), "http://127.0.0.1:8081/chat");
    char message[1024];
    menu_read_str("Message to local LLM", "", message, sizeof(message));
    if (!message[0]) return;
    char tmp[] = "/tmp/htsn_llm_XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) {
        printf("  Could not create temp file.\n");
        menu_pause();
        return;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        printf("  Could not write request.\n");
        menu_pause();
        return;
    }
    fputs("{\"message\":\"", f);
    menu_json_escape(f, message);
    fputs("\",\"history\":[]}", f);
    fclose(f);
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "curl -sS -m 60 -H 'Content-Type: application/json' --data-binary @'%s' '%s' 2>/dev/null",
             tmp, url);
    FILE *p = popen(cmd, "r");
    char *body = malloc(MENU_BUF);
    if (!p || !body) {
        if (p) pclose(p);
        free(body);
        unlink(tmp);
        printf("  curl not available or request failed.\n");
        menu_pause();
        return;
    }
    size_t len = fread(body, 1, MENU_BUF - 1, p);
    body[len] = '\0';
    pclose(p);
    unlink(tmp);
    char reply[4096];
    if (menu_json_extract(body, "response", reply, sizeof(reply)) ||
        menu_json_extract(body, "reply", reply, sizeof(reply)) ||
        menu_json_extract(body, "message", reply, sizeof(reply))) {
        printf("\n  Assistant: %s\n", reply);
    } else {
        printf("\n  Assistant (raw): %s\n", body);
    }
    char action[256];
    if (menu_json_extract(body, "action", action, sizeof(action)) && action[0])
        printf("  Action: %s\n", action);
    free(body);
    menu_pause();
}

static void menu_ai(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("AI Assistant", "Local LLM chat plus the AI decisions log.");
        menu_print_table(&app->db, "AI decisions",
            "SELECT datetime(ts,'unixepoch') AS ts,device_id,action,source,"
            "substr(reason,1,60) AS reason FROM ai_decisions ORDER BY id DESC LIMIT 50;",
            "(no decisions)");
        printf("\n  1) Ask local LLM\n");
        printf("  2) Show AI decisions\n");
        printf("  3) Clear AI decisions\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 3);
        if (ch == 0) break;
        if (ch == 1) menu_ai_chat(app);
        else if (ch == 2) {
            menu_print_table(&app->db, "AI decisions",
                "SELECT datetime(ts,'unixepoch') AS ts,device_id,action,params,reason,source,status "
                "FROM ai_decisions ORDER BY id DESC LIMIT 50;", "(no decisions)");
            menu_pause();
        } else if (ch == 3) {
            if (menu_confirm("Clear all AI decisions?", 0)) {
                menu_db_exec(&app->db, "DELETE FROM ai_decisions;");
                printf("  Cleared.\n");
            }
            menu_pause();
        }
    }
}

static void menu_export_json(htsn_app *app) {
    const char *tables[] = {
        "devices", "frame_flows", "traffic_classes", "vlan_classifications",
        "vlan_configs", "tx_offset_configs", "sync_configs", "vswitch_ports",
        "routings", "settings"
    };
    const char *path = "htsn_config_export.json";
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("  Could not write %s\n", path);
        menu_pause();
        return;
    }
    fputs("{\n", f);
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        char sql[256];
        snprintf(sql, sizeof(sql), "SELECT * FROM %s;", tables[t]);
        char **res = NULL;
        int nrow = 0, ncol = 0;
        char *err = NULL;
        if (sqlite3_get_table(app->db.handle, sql, &res, &nrow, &ncol, &err) != SQLITE_OK) {
            sqlite3_free(err);
            continue;
        }
        fprintf(f, "  \"%s\": [", tables[t]);
        for (int r = 0; r < nrow; r++) {
            if (r) fputs(",\n", f);
            fputs("    {", f);
            for (int c = 0; c < ncol; c++) {
                if (c) fputs(", ", f);
                fprintf(f, "\"%s\": ", res[c]);
                const char *val = res[(r + 1) * ncol + c];
                if (!val) {
                    fputs("null", f);
                } else {
                    fputc('"', f);
                    menu_json_escape(f, val);
                    fputc('"', f);
                }
            }
            fputs("}", f);
        }
        fprintf(f, "]%s\n", (t + 1 < sizeof(tables) / sizeof(tables[0])) ? "," : "");
        sqlite3_free_table(res);
    }
    fputs("}\n", f);
    fclose(f);
    printf("  Exported configuration JSON to %s\n", path);
    menu_pause();
}

static void menu_settings(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Settings", "System settings stored in the settings table.");
        menu_print_table(&app->db, "Settings",
            "SELECT key,value FROM settings ORDER BY key;", "(empty)");
        printf("\n  1) Set MQTT broker (saved only; restart to apply)\n");
        printf("  2) Set LLM bridge URL\n");
        printf("  3) Export configuration JSON\n");
        printf("  4) Clear a setting\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 4);
        if (ch == 0) break;
        if (ch == 1) {
            char buf[256];
            menu_setting_get(&app->db, "broker", buf, sizeof(buf), "127.0.0.1:1883");
            menu_read_str("MQTT broker", buf, buf, sizeof(buf));
            menu_setting_set(&app->db, "broker", buf);
            printf("  Saved. Restart the CLI to apply the broker address.\n");
            menu_pause();
        } else if (ch == 2) {
            char buf[512];
            menu_setting_get(&app->db, "llm_url", buf, sizeof(buf),
                             "http://127.0.0.1:8081/chat");
            menu_read_str("LLM bridge URL", buf, buf, sizeof(buf));
            menu_setting_set(&app->db, "llm_url", buf);
            printf("  Saved.\n");
            menu_pause();
        } else if (ch == 3) {
            menu_export_json(app);
        } else if (ch == 4) {
            char key[256];
            menu_read_str("Setting key", "", key, sizeof(key));
            if (key[0]) {
                sqlite3_stmt *st = NULL;
                if (sqlite3_prepare_v2(app->db.handle,
                    "DELETE FROM settings WHERE key=?;", -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_finalize(st);
                }
                printf("  Removed %s\n", key);
                menu_pause();
            }
        }
    }
}

static void menu_backend(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Backend / MQTT", "MQTT listeners, service health and event log.");
        printf("\n  Broker: %s:%d\n", app->config.mqtt_host, app->config.mqtt_port);
        printf("  Services:\n");
        system("systemctl is-active htsn-cli htsn-nodered htsn-preempt 2>/dev/null | paste -sd' ' -");
        menu_print_table(&app->db, "Recent events",
            "SELECT datetime(ts,'unixepoch') AS ts,type,source,line "
            "FROM trace_log ORDER BY id DESC LIMIT 20;", "(no events)");
        printf("\n  1) Listen to tsn/# for 5s\n");
        printf("  2) Listen to tsn/status for 5s\n");
        printf("  3) Show full event log\n");
        printf("  4) Clear events\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 4);
        if (ch == 0) break;
        if (ch == 1) { menu_mqtt_listen(app, "tsn/#", 5); menu_pause(); }
        else if (ch == 2) { menu_mqtt_listen(app, "tsn/status", 5); menu_pause(); }
        else if (ch == 3) {
            menu_print_table(&app->db, "Events",
                "SELECT datetime(ts,'unixepoch') AS ts,type,source,line "
                "FROM trace_log ORDER BY id DESC LIMIT 100;", "(no events)");
            menu_pause();
        } else if (ch == 4) {
            if (menu_confirm("Clear all events?", 0)) {
                menu_db_exec(&app->db, "DELETE FROM trace_log;");
                printf("  Cleared.\n");
            }
            menu_pause();
        }
    }
}

static void menu_camera_url(htsn_app *app, const char *id, const char *suffix) {
    char ip[64] = "";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(app->db.handle, "SELECT ip FROM devices WHERE id=?;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *v = sqlite3_column_text(st, 0);
            if (v) htsn_strlcpy(ip, (const char *)v, sizeof(ip));
        }
        sqlite3_finalize(st);
    }
    if (!ip[0]) {
        printf("  No IP for device %s\n", id);
        return;
    }
    printf("  http://%s/%s\n", ip, suffix);
}

static void menu_cameras(htsn_app *app) {
    for (;;) {
        menu_clear();
        menu_banner("Cameras", "ESP32-CAM feeds, last frame and live stream URLs.");
        menu_print_table(&app->db, "Camera-capable devices",
            "SELECT id,name,ip,kind FROM devices WHERE ip IS NOT NULL AND ip!='' ORDER BY id;",
            "(no devices with IP)");
        printf("\n  1) Show last frame URL\n");
        printf("  2) Show live stream URL\n");
        printf("  3) Download last frame to /tmp\n");
        printf("  0) Back\n");
        int ch = menu_read_int("Select", 0, 0, 3);
        if (ch == 0) break;
        char id[HTSN_MAX_STR];
        menu_read_str("Device ID", "", id, sizeof(id));
        if (!id[0]) continue;
        if (ch == 1) { menu_camera_url(app, id, "last.jpg"); menu_pause(); }
        else if (ch == 2) { menu_camera_url(app, id, "stream"); menu_pause(); }
        else if (ch == 3) {
            char ip[64] = "";
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(app->db.handle, "SELECT ip FROM devices WHERE id=?;",
                                   -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW) {
                    const unsigned char *v = sqlite3_column_text(st, 0);
                    if (v) htsn_strlcpy(ip, (const char *)v, sizeof(ip));
                }
                sqlite3_finalize(st);
            }
            if (!ip[0]) {
                printf("  No IP for device %s\n", id);
            } else {
                char dst[512], cmd[1024];
                snprintf(dst, sizeof(dst), "/tmp/htsn_%s_last.jpg", id);
                snprintf(cmd, sizeof(cmd),
                         "curl -fsS -m 5 -o '%s' 'http://%s/last.jpg'", dst, ip);
                int rc = system(cmd);
                if (rc == 0) printf("  Saved %s\n", dst);
                else printf("  Download failed.\n");
            }
            menu_pause();
        }
    }
}

static void menu_wireshark(void) {
    menu_clear();
    menu_banner("Wireshark", "Launch a fullscreen eth0 capture through the VNC helper.");
    const char *script = getenv("HTSN_WIRESHARK_SCRIPT");
    if (!script || !script[0]) script = "/home/htsn/vnc-wireshark/launch-wireshark.sh";
    if (access(script, X_OK) == 0) system(script);
    else printf("  Launch script not found: %s\n", script);
    printf("  Open: http://<rpi-ip>:6080/vnc.html?autoconnect=true\n");
    menu_pause();
}

htsn_error htsn_menu_run(htsn_app *app) {
    if (!app) return HTSN_ERR_INVALID_ARG;
    g_color = isatty(STDOUT_FILENO) ? 1 : 0;
    for (;;) {
        if (g_eof) break;
        menu_clear();
        menu_banner("HTSN Terminal GUI",
                    "Node-RED dashboard replacement. Select a number and press Enter.");
        printf("\n  DB: %s   MQTT: %s:%d   Devices: %zu\n\n",
               app->config.db_path, app->config.mqtt_host, app->config.mqtt_port,
               htsn_device_manager_count(app->devices));
        printf("   1) Overview / Live\n");
        printf("   2) Devices\n");
        printf("   3) Deploy & Apply\n");
        printf("   4) FrameFlows 802.1Q\n");
        printf("   5) TrafficClassifications 802.1Q\n");
        printf("   6) VLANConfigs 802.1Q\n");
        printf("   7) TxOffsetConfigs 802.1Q\n");
        printf("   8) PTP / gPTP settings (802.1AS)\n");
        printf("   9) Topology & Routing\n");
        printf("  10) Generate Network Configuration\n");
        printf("  11) Virtual TSN Switch\n");
        printf("  12) Endpoint commands\n");
        printf("  13) Monitor\n");
        printf("  14) Firmware\n");
        printf("  15) AI Assistant\n");
        printf("  16) Settings\n");
        printf("  17) Backend / MQTT\n");
        printf("  18) Cameras\n");
        printf("  19) Wireshark\n");
        printf("   0) Exit\n");
        int ch = menu_read_int("Select", 0, 0, 19);
        if (g_eof || ch == 0) break;
        if (ch == 1) menu_overview(app);
        else if (ch == 2) menu_devices(app);
        else if (ch == 3) menu_deploy(app);
        else if (ch == 4) menu_table_editor(app, &SPEC_FRAME_FLOWS);
        else if (ch == 5) menu_classifications(app);
        else if (ch == 6) menu_table_editor(app, &SPEC_VLAN_CONFIGS);
        else if (ch == 7) menu_table_editor(app, &SPEC_TXOFF);
        else if (ch == 8) menu_ptp(app);
        else if (ch == 9) menu_topology(app);
        else if (ch == 10) menu_netcfg(app);
        else if (ch == 11) menu_vswitch(app);
        else if (ch == 12) menu_endpoint(app);
        else if (ch == 13) menu_monitor(app);
        else if (ch == 14) menu_firmware(app);
        else if (ch == 15) menu_ai(app);
        else if (ch == 16) menu_settings(app);
        else if (ch == 17) menu_backend(app);
        else if (ch == 18) menu_cameras(app);
        else if (ch == 19) menu_wireshark();
    }
    printf("\nExiting HTSN Terminal GUI.\n");
    return HTSN_OK;
}
