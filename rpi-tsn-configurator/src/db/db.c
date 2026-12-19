#include "db/db.h"

#include "common/str_util.h"

#include "common/log.h"
#include "common/str_util.h"

#include <stdio.h>
#include <string.h>

static const char *SCHEMA =
    "CREATE TABLE IF NOT EXISTS devices ("
    "  id TEXT PRIMARY KEY, name TEXT, ip TEXT, mac TEXT, kind TEXT,"
    "  firmware TEXT, status INTEGER, last_seen INTEGER,"
    "  domain TEXT DEFAULT 'default', heartbeat_at INTEGER DEFAULT 0"
    ");"
    "CREATE TABLE IF NOT EXISTS domains ("
    "  id TEXT PRIMARY KEY, name TEXT, description TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS device_tsn_features ("
    "  device_id TEXT, feature TEXT,"
    "  FOREIGN KEY(device_id) REFERENCES devices(id) ON DELETE CASCADE"
    ");"
    "CREATE TABLE IF NOT EXISTS qos_configs ("
    "  device_id TEXT PRIMARY KEY, priority INTEGER, traffic_class INTEGER,"
    "  bandwidth_kbps INTEGER, latency_ms INTEGER, preemption INTEGER,"
    "  FOREIGN KEY(device_id) REFERENCES devices(id) ON DELETE CASCADE"
    ");"
    "CREATE TABLE IF NOT EXISTS vlan_groups ("
    "  id TEXT PRIMARY KEY, name TEXT, vlan_id INTEGER"
    ");"
    "CREATE TABLE IF NOT EXISTS vlan_members ("
    "  group_id TEXT, device_id TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS tas_schedules ("
    "  id TEXT PRIMARY KEY, name TEXT, cycle_time_ns INTEGER, deploy_target TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS gcl_entries ("
    "  schedule_id TEXT, \"index\" INTEGER, gate_state TEXT, duration_ns INTEGER,"
    "  FOREIGN KEY(schedule_id) REFERENCES tas_schedules(id) ON DELETE CASCADE"
    ");"
    "CREATE TABLE IF NOT EXISTS timesync_status ("
    "  id TEXT PRIMARY KEY, mode TEXT, grandmaster TEXT, offset_ns INTEGER,"
    "  quality INTEGER"
    ");"
    "CREATE TABLE IF NOT EXISTS sensors ("
    "  device_id TEXT, sensor_id TEXT, type TEXT, name TEXT, value REAL,"
    "  unit TEXT, healthy INTEGER, last_update INTEGER,"
    "  PRIMARY KEY(device_id, sensor_id),"
    "  FOREIGN KEY(device_id) REFERENCES devices(id) ON DELETE CASCADE"
    ");"
    "CREATE TABLE IF NOT EXISTS settings ("
    "  key TEXT PRIMARY KEY, value TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS tsn_streams ("
    "  stream_id TEXT PRIMARY KEY, name TEXT, talker TEXT, vlan_id INTEGER,"
    "  max_latency_ns INTEGER, max_interval_ns INTEGER, priority INTEGER,"
    "  data_frame_prio INTEGER, status INTEGER CHECK(status IN (0,1,2,3)),"
    "  comment TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS tsn_stream_members ("
    "  stream_id TEXT, role TEXT, device_id TEXT,"
    "  FOREIGN KEY(stream_id) REFERENCES tsn_streams(stream_id) ON DELETE CASCADE"
    ");"
    "CREATE TABLE IF NOT EXISTS trace_log ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  ts INTEGER, type INTEGER, source TEXT, line TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS timesync_reports ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  device_id TEXT, ts INTEGER, offset_ns INTEGER, jitter_ns INTEGER,"
    "  packet_count INTEGER, packet_loss INTEGER, status TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS config_versions ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name TEXT, device_id TEXT, created_at INTEGER, payload TEXT"
    ");"
    /* ---- Node-RED dashboard tables (now owned by the C terminal GUI) ---- */
    "CREATE TABLE IF NOT EXISTS frame_flows ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  sender TEXT, receiver TEXT, pcp INTEGER, vlan_tagged INTEGER,"
    "  arrival_model TEXT, period_ms INTEGER, jitter_ns INTEGER, burst INTEGER,"
    "  preempt INTEGER DEFAULT 0,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS traffic_classes ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name TEXT, flow TEXT, express INTEGER, scheduling TEXT,"
    "  preempt INTEGER, tas_gcl TEXT,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS vlan_classifications ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  frame TEXT, vlan_name TEXT, vlan_id INTEGER,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS vlan_configs ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  vlan TEXT, send_activity TEXT, port TEXT,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS tx_offset_configs ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  sender TEXT, flow TEXT, period_ms INTEGER, tx_offset_us INTEGER,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS sync_configs ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name TEXT, traffic_class TEXT, grandmaster TEXT, sync_client TEXT,"
    "  delay_mechanism TEXT DEFAULT 'E2E', peer_delay INTEGER DEFAULT 0,"
    "  domain_number INTEGER, gm_priority INTEGER,"
    "  clock_class INTEGER DEFAULT 6, clock_accuracy INTEGER DEFAULT 192,"
    "  sync_period_ms INTEGER, announce_interval_ms INTEGER DEFAULT 2000,"
    "  delay_req_interval_ms INTEGER DEFAULT 1000,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS vswitch_ports ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  port TEXT, pvid INTEGER, allowed TEXT, pcpmap TEXT,"
    "  cbs_kbps INTEGER, preempt INTEGER"
    ");"
    "CREATE TABLE IF NOT EXISTS vswitch_status ("
    "  name TEXT PRIMARY KEY, value TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS routings ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  flow TEXT, path TEXT,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS ptp_streams ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name TEXT, chain TEXT, domain INTEGER, messages TEXT,"
    "  created_at INTEGER DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE IF NOT EXISTS config_reports ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  created_at INTEGER DEFAULT (strftime('%s','now')),"
    "  complete INTEGER, mechanisms TEXT, classification TEXT,"
    "  scheduling TEXT, report TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS firmware ("
    "  file TEXT PRIMARY KEY, version TEXT, size INTEGER,"
    "  crc32 TEXT, kind INTEGER DEFAULT -1, uploaded_at INTEGER"
    ");"
    "CREATE TABLE IF NOT EXISTS latency_log ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  device_id TEXT, ts INTEGER, latency_ms REAL"
    ");"
    "CREATE TABLE IF NOT EXISTS recordings ("
    "  device_id TEXT, path TEXT, recorded_at INTEGER, detections TEXT,"
    "  PRIMARY KEY(device_id, path)"
    ");"
    "CREATE TABLE IF NOT EXISTS ai_decisions ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  ts INTEGER, device_id TEXT, action TEXT, params TEXT,"
    "  reason TEXT, source TEXT, status TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS sonar_sweeps ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  device_id TEXT, ts INTEGER, sweep_id INTEGER, sweep TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS fx_data ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  ts INTEGER, src TEXT, data_id TEXT, value REAL, text TEXT"
    ");";

static htsn_error run_migration(htsn_db *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db->handle, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK && err != NULL) {
        if (strstr(err, "duplicate column name") == NULL) {
            htsn_log(HTSN_LOG_WARN, "migration step skipped: %s", err);
        }
        sqlite3_free(err);
    }
    return HTSN_OK;
}

htsn_error htsn_db_open(htsn_db *db, const char *path) {
    if (!db || !path) return HTSN_ERR_INVALID_ARG;
    memset(db, 0, sizeof(*db));
    int rc = sqlite3_open(path, &db->handle);
    if (rc != SQLITE_OK) {
        htsn_log(HTSN_LOG_ERROR, "sqlite open failed: %s", sqlite3_errmsg(db->handle));
        return HTSN_ERR_DB;
    }
    /* Enforce the FOREIGN KEY clauses declared in the schema. SQLite keeps this
     * off by default, so without it orphans accumulate. Must be set per
     * connection (it is not persisted). */
    sqlite3_exec(db->handle, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
    htsn_strlcpy(db->path, path, sizeof(db->path));
    return htsn_db_migrate(db);
}

htsn_error htsn_db_migrate(htsn_db *db) {
    char *err = NULL;
    int rc = sqlite3_exec(db->handle, SCHEMA, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        htsn_log(HTSN_LOG_ERROR, "migrate failed: %s", err ? err : "unknown");
        sqlite3_free(err);
        return HTSN_ERR_DB;
    }
    /* Versioned migrations: user_version tracks the schema level so a future
     * migration only needs one more step here instead of string-matching
     * "duplicate column name" in ALTER TABLE (the old approach). */
    int ver = 0;
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db->handle, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) {
            ver = sqlite3_column_int(st, 0);
        }
        if (st) sqlite3_finalize(st);
    }
    /* existing databases created before the preemption column */
    if (ver < 1) {
        run_migration(db, "ALTER TABLE qos_configs ADD COLUMN preemption INTEGER DEFAULT 0;");
        run_migration(db, "ALTER TABLE devices ADD COLUMN domain TEXT DEFAULT 'default';");
        run_migration(db, "ALTER TABLE devices ADD COLUMN heartbeat_at INTEGER DEFAULT 0;");
        ver = 1;
    }
    /* Future schema changes: add `if (ver < N) { ...; ver = N; }` steps here. */
    if (ver < 2) {
        ver = 2;
    }
    /* Terminal GUI (Node-RED replacement) needs the dashboard columns that
     * older databases did not have. */
    if (ver < 3) {
        run_migration(db, "ALTER TABLE devices ADD COLUMN usb TEXT DEFAULT '';");
        run_migration(db, "ALTER TABLE sensors ADD COLUMN smin REAL;");
        run_migration(db, "ALTER TABLE sensors ADD COLUMN smax REAL;");
        run_migration(db, "ALTER TABLE sensors ADD COLUMN acc REAL;");
        ver = 3;
    }
    {
        char sql[64];
        snprintf(sql, sizeof(sql), "PRAGMA user_version=%d;", ver);
        sqlite3_exec(db->handle, sql, NULL, NULL, NULL);
    }
    return HTSN_OK;
}

void htsn_db_close(htsn_db *db) {
    if (db && db->handle) {
        sqlite3_close(db->handle);
        db->handle = NULL;
    }
}
