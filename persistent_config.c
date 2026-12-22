/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Weidmueller Interface GmbH & Co. KG */
/*
 * persistent_config.c  Persistent JSON configuration for bridges and ports
 */

#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>

#include <cjson/cJSON.h>

#include "ctl_socket_server.h"
#include "config_apply.h"
#include "json_utils.h"
#include "persistent_config.h"
#include "log.h"
#include "driver.h"

/** Report that an unset configuration field uses its default value.
 * The note is written to the log and, during an mstpctl command, also
 * returned to mstpctl.
 * @param br_name Bridge interface name used in the log message.
 * @param port_name Port interface name, or NULL for a bridge-level field.
 * @param field Configuration field name to report.
 */
static void report_config_default(const char *br_name, const char *port_name,
                                  const char *field)
{
    if(port_name)
    {
        INFO("Bridge '%s' port '%s': '%s' not set; using default",
             br_name, port_name, field);
        ctl_err_log("Bridge '%s' port '%s': '%s' not set; using default.\n",
                    br_name, port_name, field);
    }
    else
    {
        INFO("Bridge '%s': '%s' not set; using default", br_name, field);
        ctl_err_log("Bridge '%s': '%s' not set; using default.\n",
                    br_name, field);
    }
}

static const char *const root_keys[] = { "bridges", NULL };

static const char *const bridge_keys[] = {
    "force-protocol-version", "bridge-priority", "bridge-max-age",
    "bridge-forward-delay", "hello-time", "tx-hold-count", "ageing-time",
    "mstp", "ports", NULL
};

static const char *const bridge_mstp_keys[] = {
    "max-hops", "mst-config-id", "vid2fid", "fid2mstid", "msti", NULL
};

static const char *const mst_config_id_keys[] = {
    "configuration-name", "revision-level", NULL
};

static const char *const vid2fid_entry_keys[] = { "fid", "vids", NULL };

static const char *const fid2mstid_entry_keys[] = { "mstid", "fids", NULL };

static const char *const bridge_msti_keys[] = { "bridge-priority", NULL };

static const char *const port_keys[] = {
    "port-priority", "admin-external-cost", "admin-point-to-point",
    "admin-edge-port", "auto-edge-port", "restricted-role", "restricted-TCN",
    "bpdu-guard-port", "bpdu-filter-port", "network-port", "dont-txmt",
    "mstp", NULL
};

static const char *const port_mstp_keys[] = {
    "cist-admin-internal-cost", "msti", NULL
};

static const char *const port_msti_keys[] = {
    "port-priority", "admin-internal-cost", NULL
};

/** Warn about keys of a JSON object that the parser doesn't know.
 * Such keys are ignored. Since unset values fall back to their defaults, a
 * misspelled key would otherwise silently reset the setting.
 * @param br_name Bridge interface name, or NULL for the top-level object.
 * @param port_name Port interface name, or NULL outside of a port.
 * @param section Dotted path of the object within the bridge or port (e.g.
 *                "mstp.msti.1"), or NULL for the bridge or port itself.
 * @param json JSON object whose keys are checked.
 * @param known NULL-terminated list of the keys allowed in this object.
 */
static void warn_unknown_keys(const char *br_name, const char *port_name,
                              const char *section, cJSON *json,
                              const char *const known[])
{
    cJSON *item;
    cJSON_ArrayForEach(item, json)
    {
        const char *const *k;
        for(k = known; *k; ++k)
            if(!strcmp(item->string, *k))
                break;
        if(*k)
            continue;

        const char *prefix = section ? section : "";
        const char *sep = section ? "." : "";
        if(!br_name)
            WARN("Ignoring unknown top-level key '%s'", item->string);
        else if(port_name)
            WARN("Bridge '%s' port '%s': ignoring unknown key '%s%s%s'",
                 br_name, port_name, prefix, sep, item->string);
        else
            WARN("Bridge '%s': ignoring unknown key '%s%s%s'", br_name,
                 prefix, sep, item->string);
    }
}

/** Parse an MSTI object key into an MSTID.
 * @param key Decimal MSTID string.
 * @param[out] mstid Receives the MSTID on success.
 * @return true if key is a valid MSTID between 1 and MAX_MSTID.
 */
static bool parse_mstid_key(const char *key, __u16 *mstid)
{
    const char *end;
    unsigned int value;

    if(!parse_decimal_prefix(key, &end, &value) || *end != '\0'
       || value < 1 || value > MAX_MSTID)
        return false;
    *mstid = (__u16)value;
    return true;
}

/** Parse CIST bridge settings into a stored bridge configuration.
 * @param name Bridge interface name used in error messages.
 * @param json JSON object containing the bridge settings.
 * @param br_cfg Configuration object to populate.
 * @return true if the settings are valid; otherwise false.
 */
static bool parse_cist_bridge_config(const char *name, cJSON *json,
                                     stored_bridge_cfg_t *br_cfg)
{
    CIST_BridgeConfig *cfg = &br_cfg->cist_cfg;
    unsigned int u;

    switch(get_json_protocol_version(json, "force-protocol-version", &cfg->protocol_version))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'force-protocol-version' must be one of "
                  "\"stp\", \"rstp\", \"mstp\"", name);
            return false;
        case FIELD_VALID:
            cfg->set_protocol_version = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "force-protocol-version");
            break;
    }

    switch(get_json_uint(json, "bridge-priority", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'bridge-priority' must be a non-negative integer",
                  name);
            return false;
        case FIELD_VALID:
            if(!MSTP_IN_validate_priority((__u8)u))
            {
                ERROR("Bridge '%s': 'bridge-priority' must be between 0 and 15",
                      name);
                return false;
            }
            br_cfg->bridge_priority = u;
            br_cfg->set_bridge_priority = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "bridge-priority");
            break;
    }

    switch(get_json_uint(json, "bridge-max-age", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'bridge-max-age' must be a non-negative integer",
                  name);
            return false;
        case FIELD_VALID:
            cfg->bridge_max_age = u;
            cfg->set_bridge_max_age = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "bridge-max-age");
            break;
    }

    switch(get_json_uint(json, "bridge-forward-delay", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'bridge-forward-delay' must be a "
                "non-negative integer", name);
            return false;
        case FIELD_VALID:
            cfg->bridge_forward_delay = u;
            cfg->set_bridge_forward_delay = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "bridge-forward-delay");
            break;
    }

    switch(get_json_uint(json, "hello-time", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'hello-time' must be a non-negative integer",
                  name);
            return false;
        case FIELD_VALID:
            cfg->bridge_hello_time = u;
            cfg->set_bridge_hello_time = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "hello-time");
            break;
    }

    switch(get_json_uint(json, "tx-hold-count", UINT_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'tx-hold-count' must be a non-negative integer",
                  name);
            return false;
        case FIELD_VALID:
            cfg->tx_hold_count = u;
            cfg->set_tx_hold_count = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "tx-hold-count");
            break;
    }

    switch(get_json_uint(json, "ageing-time", UINT_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'ageing-time' must be a "
                "non-negative integer", name);
            return false;
        case FIELD_VALID:
            cfg->bridge_ageing_time = u;
            cfg->set_bridge_ageing_time = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "ageing-time");
            break;
    }

    return true;
}

/** Parse and store VID-to-FID mappings from an MSTP JSON object.
 * @param name Bridge interface name used in error messages.
 * @param mstp_json JSON object containing the MSTP settings.
 * @param br_cfg Configuration object whose VID-to-FID table is populated.
 * @return true if the mappings are valid or absent; otherwise false.
 */
static bool parse_vid2fid(const char *name, cJSON *mstp_json,
                          stored_bridge_cfg_t *br_cfg)
{
    cJSON *list_json = cJSON_GetObjectItemCaseSensitive(mstp_json, "vid2fid");
    if(!list_json)
    {
        report_config_default(name, NULL, "mstp.vid2fid");
        return true;
    }
    if(!cJSON_IsArray(list_json))
    {
        ERROR("Bridge '%s': 'mstp.vid2fid' must be an array", name);
        return false;
    }

    cJSON *entry;
    int i = 0;
    cJSON_ArrayForEach(entry, list_json)
    {
        unsigned int fid;
        if(!cJSON_IsObject(entry)
           || FIELD_VALID != get_json_uint(entry, "fid", UINT16_MAX, &fid)
              || !MSTP_IN_validate_fid((__u16)fid)
           || !parse_index_list(cJSON_GetObjectItemCaseSensitive(entry, "vids"),
                                1, MAX_VID, fid, br_cfg->vid2fid))
        {
            ERROR("Bridge '%s': invalid 'mstp.vid2fid' entry %d: needs a "
                  "'fid' between 0 and %d and a 'vids' array of \"N\" or "
                  "\"N-M\" strings with VIDs between 1 and %d",
                  name, i, MAX_FID, MAX_VID);
            return false;
        }

        char section[32];
        snprintf(section, sizeof(section), "mstp.vid2fid[%d]", i++);
        warn_unknown_keys(name, NULL, section, entry, vid2fid_entry_keys);
    }

    br_cfg->set_vid2fid = true;
    return true;
}

/** Parse and store FID-to-MSTID mappings from an MSTP JSON object.
 * @param name Bridge interface name used in error messages.
 * @param mstp_json JSON object containing the MSTP settings.
 * @param br_cfg Configuration object whose FID-to-MSTID table is populated.
 * @return true if the mappings are valid or absent; otherwise false.
 */
static bool parse_fid2mstid(const char *name, cJSON *mstp_json,
                           stored_bridge_cfg_t *br_cfg)
{
    cJSON *list_json = cJSON_GetObjectItemCaseSensitive(mstp_json, "fid2mstid");
    if(!list_json)
    {
        report_config_default(name, NULL, "mstp.fid2mstid");
        return true;
    }
    if(!cJSON_IsArray(list_json))
    {
        ERROR("Bridge '%s': 'mstp.fid2mstid' must be an array", name);
        return false;
    }

    cJSON *entry;
    int i = 0;
    cJSON_ArrayForEach(entry, list_json)
    {
        unsigned int mstid;
        if(!cJSON_IsObject(entry)
           || FIELD_VALID != get_json_uint(entry, "mstid", UINT16_MAX,
                                           &mstid)
              || !MSTP_IN_validate_mstid((__u16)mstid)
           || !parse_index_list(cJSON_GetObjectItemCaseSensitive(entry, "fids"),
                                0, MAX_FID, mstid, br_cfg->fid2mstid))
        {
            ERROR("Bridge '%s': invalid 'mstp.fid2mstid' entry %d: needs an "
                  "'mstid' between 0 and %d and a 'fids' array of \"N\" or "
                  "\"N-M\" strings with FIDs between 0 and %d",
                  name, i, MAX_MSTID, MAX_FID);
            return false;
        }

        char section[32];
        snprintf(section, sizeof(section), "mstp.fid2mstid[%d]", i++);
        warn_unknown_keys(name, NULL, section, entry, fid2mstid_entry_keys);
    }

    br_cfg->set_fid2mstid = true;
    return true;
}

/** Parse and store the MST configuration identifier.
 * @param name Bridge interface name used in error messages.
 * @param mstp_json JSON object containing the MSTP settings.
 * @param br_cfg Configuration object whose MST configuration identifier is set.
 * @return true if the identifier is valid or absent; otherwise false.
 */
static bool parse_mst_config_id(const char *name, cJSON *mstp_json,
                                stored_bridge_cfg_t *br_cfg)
{
    cJSON *cfg_json = cJSON_GetObjectItemCaseSensitive(mstp_json, "mst-config-id");
    if(!cfg_json)
    {
        report_config_default(name, NULL, "mstp.mst-config-id");
        return true;
    }

    cJSON *name_json = cJSON_GetObjectItemCaseSensitive(cfg_json, "configuration-name");
    if(!cJSON_IsObject(cfg_json) || !name_json || !cJSON_IsString(name_json))
    {
        ERROR("Bridge '%s': 'mstp.mst-config-id.configuration-name' must be a string",
              name);
        return false;
    }
    warn_unknown_keys(name, NULL, "mstp.mst-config-id", cfg_json,
                      mst_config_id_keys);

    const char *cfg_name = name_json->valuestring;
    size_t cfg_name_len = strlen(cfg_name);
    if(cfg_name_len > sizeof(br_cfg->mst_config_id_name))
    {
        ERROR("Bridge '%s': 'mstp.mst-config-id.configuration-name' must be "
              "at most %zu characters long", name,
              sizeof(br_cfg->mst_config_id_name));
        return false;
    }
    /* memcpy (not strncpy) avoids a bogus -Wstringop-truncation warning,
     * since the field isn't meant to be null-terminated */
    memcpy(br_cfg->mst_config_id_name, cfg_name, cfg_name_len);

    unsigned int revision = 0;
    switch(get_json_uint(cfg_json, "revision-level", UINT_MAX, &revision))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'mstp.mst-config-id.revision-level' must be a "
                  "non-negative integer", name);
            return false;
        case FIELD_VALID:
            if(revision > UINT16_MAX)
            {
                ERROR("Bridge '%s': 'mstp.mst-config-id.revision-level' must "
                      "be at most %u", name, (unsigned int)UINT16_MAX);
                return false;
            }
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "mstp.mst-config-id.revision-level");
            break;
    }
    br_cfg->mst_config_id_revision = revision;

    br_cfg->set_mst_config_id = true;
    return true;
}

/** Parse and store bridge MSTI settings from an MSTP JSON object.
 * @param name Bridge interface name used in error messages.
 * @param mstp_json JSON object containing the MSTP settings.
 * @param br_cfg Configuration object whose MSTI list is populated.
 * @return true if all MSTI settings are valid or absent; otherwise false.
 */
static bool parse_msti_list(const char *name, cJSON *mstp_json,
                            stored_bridge_cfg_t *br_cfg)
{
    cJSON *msti_json = cJSON_GetObjectItemCaseSensitive(mstp_json, "msti");
    if(!msti_json)
        return true;
    if(!cJSON_IsObject(msti_json))
    {
        ERROR("Bridge '%s': 'mstp.msti' must be an object", name);
        return false;
    }
    if(cJSON_GetArraySize(msti_json) > MAX_IMPLEMENTATION_MSTIS)
    {
        ERROR("Bridge '%s': 'mstp.msti' has more than %d entries", name,
              MAX_IMPLEMENTATION_MSTIS);
        return false;
    }

    MSTP_BridgeDefaultConfig *defaults = malloc(sizeof(*defaults));
    if(!defaults)
    {
        ERROR("Out of memory");
        return false;
    }
    const __u8 macaddr[ETH_ALEN] = { 0 };
    MSTP_IN_get_bridge_default_config(defaults, macaddr);
    __u8 default_priority = defaults->bridge_priority;
    free(defaults);

    cJSON *value;
    cJSON_ArrayForEach(value, msti_json)
    {
        const char *key = value->string;
        __u16 mstid;
        if(!parse_mstid_key(key, &mstid))
        {
            ERROR("Bridge '%s': invalid MSTID '%s' in 'mstp.msti', must be "
                  "between 1 and %d", name, key, MAX_MSTID);
            return false;
        }

        unsigned int priority = default_priority;
        if(!cJSON_IsObject(value)
            || FIELD_INVALID ==
                get_json_uint(value, "bridge-priority", UINT8_MAX, &priority)
            || !MSTP_IN_validate_priority((__u8)priority))
        {
            ERROR("Bridge '%s': 'mstp.msti.%s' must be an object with an "
                "optional non-negative integer 'bridge-priority'", name, key);
            return false;
        }

        char field[64];
        snprintf(field, sizeof(field), "mstp.msti.%hu", mstid);
        warn_unknown_keys(name, NULL, field, value, bridge_msti_keys);

        if(!cJSON_GetObjectItemCaseSensitive(value, "bridge-priority"))
        {
            snprintf(field, sizeof(field), "mstp.msti.%hu.bridge-priority",
                     mstid);
            report_config_default(name, NULL, field);
        }

        stored_msti_bridge_cfg_t *msti_cfg = calloc(1, sizeof(*msti_cfg));
        if(!msti_cfg)
        {
            ERROR("Out of memory");
            return false;
        }
        msti_cfg->mstid = mstid;
        msti_cfg->bridge_priority = (__u8)priority;
        list_add_tail(&msti_cfg->list, &br_cfg->mstis);
    }

    return true;
}

/** Parse MSTP bridge settings and their nested configuration sections.
 * @param name Bridge interface name used in error messages.
 * @param json JSON object containing the bridge settings.
 * @param br_cfg Configuration object to populate.
 * @return true if the MSTP settings are valid; otherwise false.
 */
static bool parse_mstp_bridge_config(const char *name, cJSON *json,
                                    stored_bridge_cfg_t *br_cfg)
{
    cJSON *mstp_json = cJSON_GetObjectItemCaseSensitive(json, "mstp");
    if(!mstp_json)
    {
        report_config_default(name, NULL, "mstp.max-hops");
        report_config_default(name, NULL, "mstp.mst-config-id");
        report_config_default(name, NULL, "mstp.vid2fid");
        report_config_default(name, NULL, "mstp.fid2mstid");
        return true;
    }
    if(!cJSON_IsObject(mstp_json))
    {
        ERROR("Bridge '%s': 'mstp' must be an object", name);
        return false;
    }
    warn_unknown_keys(name, NULL, "mstp", mstp_json, bridge_mstp_keys);

    unsigned int u;
    switch(get_json_uint(mstp_json, "max-hops", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s': 'mstp.max-hops' must be a non-negative integer",
                  name);
            return false;
        case FIELD_VALID:
            br_cfg->cist_cfg.max_hops = u;
            br_cfg->cist_cfg.set_max_hops = true;
            break;
        case FIELD_ABSENT:
            report_config_default(name, NULL, "mstp.max-hops");
            break;
    }

    return parse_mst_config_id(name, mstp_json, br_cfg)
        && parse_vid2fid(name, mstp_json, br_cfg)
        && parse_fid2mstid(name, mstp_json, br_cfg)
        && parse_msti_list(name, mstp_json, br_cfg);
}

/** Read an optional CIST boolean field and update its value and set flag.
 * @param br_name Bridge interface name used in error messages.
 * @param port_name Port interface name used in error messages.
 * @param json JSON object containing the field.
 * @param key Name of the boolean field to read.
 * @param value_field Receives the parsed boolean when the field is present.
 * @param set_field Set to true when the field is present and valid.
 * @return true if the field is absent or valid; otherwise false.
 */
static bool set_cist_bool_field(const char *br_name, const char *port_name,
                                cJSON *json, const char *key,
                                bool *value_field, bool *set_field)
{
    bool b;
    switch(get_json_bool(json, key, &b))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s' port '%s': '%s' must be a boolean", br_name,
                  port_name, key);
            return false;
        case FIELD_VALID:
            *value_field = b;
            *set_field = true;
            break;
        case FIELD_ABSENT:
            report_config_default(br_name, port_name, key);
            break;
    }
    return true;
}

/** Parse and validate CIST port settings from a JSON object.
 * @param br_name Bridge interface name used in error messages.
 * @param port_name Port interface name used in error messages.
 * @param json JSON object containing the port settings.
 * @param port_cfg Port configuration object to populate.
 * @return true if the CIST settings are valid; otherwise false.
 */
static bool parse_cist_port_config(const char *br_name, const char *port_name,
                                   cJSON *json, stored_port_cfg_t *port_cfg)
{
    CIST_PortConfig *cfg = &port_cfg->cist_cfg;
    unsigned int u;
    const char *validation_error;

    switch(get_json_uint(json, "port-priority", UINT8_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s' port '%s': 'port-priority' must be an "
                  "non-negative integer", br_name, port_name);
            return false;
        case FIELD_VALID:
            if(!MSTP_IN_validate_priority((__u8)u))
            {
                ERROR("Bridge '%s' port '%s': 'port-priority' must be "
                      "between 0 and 15", br_name, port_name);
                return false;
            }
            port_cfg->port_priority = u;
            port_cfg->set_port_priority = true;
            break;
        case FIELD_ABSENT:
            report_config_default(br_name, port_name, "port-priority");
            break;
    }

    switch(get_json_uint(json, "admin-external-cost",
                         UINT32_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s' port '%s': "
                  "'admin-external-cost' must be a "
                  "non-negative integer", br_name, port_name);
            return false;
        case FIELD_VALID:
            cfg->admin_external_port_path_cost = u;
            cfg->set_admin_external_port_path_cost = true;
            break;
        case FIELD_ABSENT:
            report_config_default(br_name, port_name,
                                  "admin-external-cost");
            break;
    }

    switch(get_json_admin_p2p(json, "admin-point-to-point", &cfg->admin_p2p))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s' port '%s': 'admin-point-to-point' must be \"auto\", "
                  "\"yes\" or \"no\"", br_name, port_name);
            return false;
        case FIELD_VALID:
            cfg->set_admin_p2p = true;
            break;
        case FIELD_ABSENT:
            report_config_default(br_name, port_name, "admin-point-to-point");
            break;
    }

    if(!set_cist_bool_field(br_name, port_name, json, "admin-edge-port",
                            &cfg->admin_edge_port,
                            &cfg->set_admin_edge_port)
       || !set_cist_bool_field(br_name, port_name, json, "auto-edge-port",
                              &cfg->auto_edge_port, &cfg->set_auto_edge_port)
       || !set_cist_bool_field(br_name, port_name, json, "restricted-role",
                              &cfg->restricted_role,
                              &cfg->set_restricted_role)
       || !set_cist_bool_field(br_name, port_name, json, "restricted-TCN",
                              &cfg->restricted_tcn,
                              &cfg->set_restricted_tcn)
       || !set_cist_bool_field(br_name, port_name, json, "bpdu-guard-port",
                              &cfg->bpdu_guard_port,
                              &cfg->set_bpdu_guard_port)
       || !set_cist_bool_field(br_name, port_name, json, "bpdu-filter-port",
                              &cfg->bpdu_filter_port,
                              &cfg->set_bpdu_filter_port)
       || !set_cist_bool_field(br_name, port_name, json, "network-port",
                              &cfg->network_port, &cfg->set_network_port)
       || !set_cist_bool_field(br_name, port_name, json, "dont-txmt",
                              &cfg->dont_txmt, &cfg->set_dont_txmt))
        return false;

    validation_error = MSTP_IN_validate_cist_port_config(cfg);
    if(validation_error)
    {
        ERROR("Bridge '%s' port '%s': invalid CIST configuration: %s",
              br_name, port_name, validation_error);
        return false;
    }

    return true;
}

/** Parse and store per-MSTI port settings from an MSTP JSON object.
 * @param br_name Bridge interface name used in error messages.
 * @param port_name Port interface name used in error messages.
 * @param mstp_json JSON object containing the MSTP settings.
 * @param port_cfg Port configuration whose MSTI list is populated.
 * @return true if all MSTI settings are valid or absent; otherwise false.
 */
static bool parse_msti_port_list(const char *br_name, const char *port_name,
                                 cJSON *mstp_json,
                                 stored_port_cfg_t *port_cfg)
{
    cJSON *msti_json = cJSON_GetObjectItemCaseSensitive(mstp_json, "msti");
    if(!msti_json)
        return true;
    if(!cJSON_IsObject(msti_json))
    {
        ERROR("Bridge '%s' port '%s': 'mstp.msti' must be an object",
              br_name, port_name);
        return false;
    }
    if(cJSON_GetArraySize(msti_json) > MAX_IMPLEMENTATION_MSTIS)
    {
        ERROR("Bridge '%s' port '%s': 'mstp.msti' has more than %d entries",
              br_name, port_name, MAX_IMPLEMENTATION_MSTIS);
        return false;
    }

    MSTP_PortDefaultConfig defaults;
    MSTP_IN_get_port_default_config(&defaults);
    cJSON *value;
    cJSON_ArrayForEach(value, msti_json)
    {
        const char *key = value->string;
        __u16 mstid;
        if(!parse_mstid_key(key, &mstid) || !cJSON_IsObject(value))
        {
            ERROR("Bridge '%s' port '%s': invalid 'mstp.msti' entry '%s', "
                  "must be an MSTID between 1 and %d with an object value",
                  br_name, port_name, key, MAX_MSTID);
            return false;
        }

        char field[64];
        snprintf(field, sizeof(field), "mstp.msti.%hu", mstid);
        warn_unknown_keys(br_name, port_name, field, value, port_msti_keys);

        stored_msti_port_cfg_t *msti_cfg = calloc(1, sizeof(*msti_cfg));
        if(!msti_cfg)
        {
            ERROR("Out of memory");
            return false;
        }
        msti_cfg->mstid = mstid;
        msti_cfg->cfg = defaults.msti_cfg;

        unsigned int u;
        const char *validation_error;
        switch(get_json_uint(value, "port-priority", UINT8_MAX, &u))
        {
            case FIELD_INVALID:
                ERROR("Bridge '%s' port '%s': "
                      "'mstp.msti.%s.port-priority' must be a "
                      "non-negative integer", br_name, port_name, key);
                free(msti_cfg);
                return false;
            case FIELD_VALID:
                msti_cfg->cfg.port_priority = u;
                msti_cfg->cfg.set_port_priority = true;
                break;
            case FIELD_ABSENT:
                snprintf(field, sizeof(field), "mstp.msti.%hu.port-priority",
                         mstid);
                report_config_default(br_name, port_name, field);
                break;
        }

        switch(get_json_uint(value, "admin-internal-cost",
                     UINT32_MAX, &u))
        {
            case FIELD_INVALID:
                ERROR("Bridge '%s' port '%s': "
                      "'mstp.msti.%s.admin-internal-cost' must "
                      "be a non-negative integer", br_name, port_name, key);
                free(msti_cfg);
                return false;
            case FIELD_VALID:
                msti_cfg->cfg.admin_internal_port_path_cost = u;
                msti_cfg->cfg.set_admin_internal_port_path_cost = true;
                break;
            case FIELD_ABSENT:
                snprintf(field, sizeof(field),
                         "mstp.msti.%hu.admin-internal-cost", mstid);
                report_config_default(br_name, port_name, field);
                break;
        }

        validation_error = MSTP_IN_validate_msti_port_config(&msti_cfg->cfg);
        if(validation_error)
        {
            ERROR("Bridge '%s' port '%s': invalid 'mstp.msti.%s' config: %s",
                  br_name, port_name, key, validation_error);
            free(msti_cfg);
            return false;
        }

        list_add_tail(&msti_cfg->list, &port_cfg->mstis);
    }

    return true;
}

/** Parse MSTP port settings and their nested MSTI configuration.
 * @param br_name Bridge interface name used in error messages.
 * @param port_name Port interface name used in error messages.
 * @param json JSON object containing the port settings.
 * @param port_cfg Port configuration object to populate.
 * @return true if the MSTP settings are valid; otherwise false.
 */
static bool parse_mstp_port_config(const char *br_name, const char *port_name,
                                   cJSON *json, stored_port_cfg_t *port_cfg)
{
    cJSON *mstp_json = cJSON_GetObjectItemCaseSensitive(json, "mstp");
    if(!mstp_json)
    {
        report_config_default(br_name, port_name,
                              "mstp.cist-admin-internal-cost");
        return true;
    }
    if(!cJSON_IsObject(mstp_json))
    {
        ERROR("Bridge '%s' port '%s': 'mstp' must be an object", br_name,
              port_name);
        return false;
    }
    warn_unknown_keys(br_name, port_name, "mstp", mstp_json, port_mstp_keys);

    unsigned int u;
    switch(get_json_uint(mstp_json, "cist-admin-internal-cost",
                         UINT32_MAX, &u))
    {
        case FIELD_INVALID:
            ERROR("Bridge '%s' port '%s': "
                  "'mstp.cist-admin-internal-cost' must be an "
                  "non-negative integer", br_name, port_name);
            return false;
        case FIELD_VALID:
            if(!MSTP_IN_validate_path_cost(u))
            {
                ERROR("Bridge '%s' port '%s': "
                      "'mstp.cist-admin-internal-cost' must be at most %u",
                      br_name, port_name, MAX_PATH_COST);
                return false;
            }
            port_cfg->cist_admin_internal_port_path_cost = u;
            port_cfg->set_cist_internal_port_path_cost = true;
            break;
        case FIELD_ABSENT:
            report_config_default(br_name, port_name,
                                  "mstp.cist-admin-internal-cost");
            break;
    }

        return parse_msti_port_list(br_name, port_name, mstp_json, port_cfg);
}

/** Parse a port JSON object into a stored port configuration.
 * @param br_name Bridge interface name used in error messages.
 * @param name Port interface name and JSON object key.
 * @param json JSON object containing the port settings.
 * @param[out] out Receives the allocated port configuration on success.
 * @return true if the port settings are valid; otherwise false.
 */
static bool parse_port_config(const char *br_name, const char *name,
                                  cJSON *json, stored_port_cfg_t **out)
{
    stored_port_cfg_t *port_cfg;

    if(strlen(name) >= sizeof(port_cfg->name))
    {
        ERROR("Bridge '%s': port name '%s' is too long", br_name, name);
        return false;
    }
    if(!cJSON_IsObject(json))
    {
        ERROR("Bridge '%s': configuration for port '%s' is not an object",
              br_name, name);
        return false;
    }
    warn_unknown_keys(br_name, name, NULL, json, port_keys);

    if(!(port_cfg = calloc(1, sizeof(*port_cfg))))
    {
        ERROR("Out of memory");
        return false;
    }
    MSTP_PortDefaultConfig defaults;
    MSTP_IN_get_port_default_config(&defaults);
    port_cfg->cist_cfg = defaults.cist_cfg;
    port_cfg->port_priority = defaults.msti_cfg.port_priority;
    port_cfg->set_port_priority = defaults.msti_cfg.set_port_priority;
    port_cfg->cist_admin_internal_port_path_cost =
        defaults.msti_cfg.admin_internal_port_path_cost;
    port_cfg->set_cist_internal_port_path_cost =
        defaults.msti_cfg.set_admin_internal_port_path_cost;

    strcpy(port_cfg->name, name);
    INIT_LIST_HEAD(&port_cfg->mstis);

    if(!parse_cist_port_config(br_name, name, json, port_cfg)
         || !parse_mstp_port_config(br_name, name, json, port_cfg))
    {
        free_port_cfg(port_cfg);
        return false;
    }

    *out = port_cfg;
    return true;
}

/** Parse all port configurations in a bridge JSON object.
 * @param br_name Bridge interface name used in error messages.
 * @param json JSON object containing the bridge settings.
 * @param br_cfg Bridge configuration whose port list is populated.
 * @return true if all port configurations are valid or absent; otherwise false.
 */
static bool parse_ports(const char *br_name, cJSON *json,
                        stored_bridge_cfg_t *br_cfg)
{
    cJSON *ports_json = cJSON_GetObjectItemCaseSensitive(json, "ports");
    if(!ports_json)
        return true;
    if(!cJSON_IsObject(ports_json))
    {
        ERROR("Bridge '%s': 'ports' must be an object", br_name);
        return false;
    }

    cJSON *value;
    cJSON_ArrayForEach(value, ports_json)
    {
        const char *name = value->string;
        stored_port_cfg_t *port_cfg;
        if(!parse_port_config(br_name, name, value, &port_cfg))
            return false;
        list_add_tail(&port_cfg->list, &br_cfg->ports);
    }

    return true;
}

/** Parse and validate a complete bridge JSON object.
 * @param name Bridge interface name and JSON object key.
 * @param json JSON object containing the bridge settings.
 * @param[out] out Receives the allocated bridge configuration on success.
 * @return true if the bridge configuration is valid; otherwise false.
 */
static bool parse_bridge_config(const char *name, cJSON *json,
                                stored_bridge_cfg_t **out)
{
    stored_bridge_cfg_t *br_cfg;
    const char *validation_error;

    if(strlen(name) >= sizeof(br_cfg->name))
    {
        ERROR("Bridge name '%s' is too long", name);
        return false;
    }
    if(!cJSON_IsObject(json))
    {
        ERROR("Configuration for bridge '%s' is not an object", name);
        return false;
    }
    warn_unknown_keys(name, NULL, NULL, json, bridge_keys);

    if(!(br_cfg = calloc(1, sizeof(*br_cfg))))
    {
        ERROR("Out of memory");
        return false;
    }
    MSTP_BridgeDefaultConfig *defaults = malloc(sizeof(*defaults));
    if(!defaults)
    {
        ERROR("Out of memory");
        free(br_cfg);
        return false;
    }
    const __u8 macaddr[ETH_ALEN] = { 0 };
    MSTP_IN_get_bridge_default_config(defaults, macaddr);
    br_cfg->cist_cfg = defaults->cist_cfg;
    br_cfg->bridge_priority = defaults->bridge_priority;
    br_cfg->set_bridge_priority = true;
    memcpy(br_cfg->vid2fid, defaults->vid2fid, sizeof(br_cfg->vid2fid));
    br_cfg->set_vid2fid = true;
    memcpy(br_cfg->fid2mstid, defaults->fid2mstid, sizeof(br_cfg->fid2mstid));
    br_cfg->set_fid2mstid = true;
    free(defaults);

    strcpy(br_cfg->name, name);
    INIT_LIST_HEAD(&br_cfg->mstis);
    INIT_LIST_HEAD(&br_cfg->ports);

    if(!parse_cist_bridge_config(name, json, br_cfg)
       || !parse_mstp_bridge_config(name, json, br_cfg)
       || !parse_ports(name, json, br_cfg))
    {
        free_bridge_cfg(br_cfg);
        return false;
    }

    validation_error = MSTP_IN_validate_cist_bridge_config(
        &br_cfg->cist_cfg, br_cfg->cist_cfg.bridge_max_age,
        br_cfg->cist_cfg.bridge_forward_delay);
    if(validation_error)
    {
        ERROR("Bridge '%s': invalid CIST configuration: %s", name,
              validation_error);
        free_bridge_cfg(br_cfg);
        return false;
    }

    *out = br_cfg;
    return true;
}

const char *persistent_config_resolve(const char *path)
{
    if(path && path[0] != '\0')
        return path;
    if(0 == access(MSTPD_ETC_CONFIG_FILE, R_OK))
        return MSTPD_ETC_CONFIG_FILE;
    if(0 == access(MSTPD_LIB_CONFIG_FILE, R_OK))
        return MSTPD_LIB_CONFIG_FILE;
    return NULL;
}

int persistent_config_load(const char *path)
{
    if(0 != access(path, F_OK))
    {
        ERROR("Configuration file %s doesn't exist", path);
        return -1;
    }

    FILE *f = fopen(path, "rb");
    if(!f)
    {
        ERROR("Couldn't open configuration file %s: %s", path,
              strerror(errno));
        return -1;
    }

    if(0 != fseek(f, 0, SEEK_END))
    {
        ERROR("Couldn't determine size of configuration file %s", path);
        fclose(f);
        return -1;
    }
    long size = ftell(f);
    if(size < 0 || 0 != fseek(f, 0, SEEK_SET))
    {
        ERROR("Couldn't determine size of configuration file %s", path);
        fclose(f);
        return -1;
    }

    /* calloc so the extra byte already NUL-terminates the buffer */
    char *buf = calloc((size_t)size + 1, sizeof(char));
    if(!buf)
    {
        ERROR("Out of memory");
        fclose(f);
        return -1;
    }
    size_t read_len = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if(read_len != (size_t)size)
    {
        ERROR("Couldn't read configuration file %s. Read less bytes than expected.", path);
        free(buf);
        return -1;
    }

    if(strlen(buf) != (size_t)size)
    {
        ERROR("Couldn't parse configuration file %s: it contains a NUL byte",
              path);
        free(buf);
        return -1;
    }

    /* require_null_terminated rejects trailing data after the JSON value */
    cJSON *root = cJSON_ParseWithOpts(buf, NULL, 1);
    if(!root)
    {
        const char *err_ptr = cJSON_GetErrorPtr();
        int line = 1;
        if(err_ptr)
        {
            const char *p;
            for(p = buf; p < err_ptr; ++p)
                if(*p == '\n')
                    ++line;
        }
        ERROR("Couldn't parse configuration file %s: invalid JSON near "
              "line %d", path, line);
        free(buf);
        return -1;
    }
    free(buf);

    cJSON *bridges_json = cJSON_GetObjectItemCaseSensitive(root, "bridges");
    if(!bridges_json || !cJSON_IsObject(bridges_json))
    {
        ERROR("Configuration file %s: missing or invalid 'bridges' object",
              path);
        cJSON_Delete(root);
        return -1;
    }
    warn_unknown_keys(NULL, NULL, NULL, root, root_keys);

    struct list_head new_configs;
    INIT_LIST_HEAD(&new_configs);

    bool ok = true;
    cJSON *value;
    cJSON_ArrayForEach(value, bridges_json)
    {
        const char *name = value->string;
        stored_bridge_cfg_t *br_cfg;
        if(!parse_bridge_config(name, value, &br_cfg))
        {
            ok = false;
            break;
        }
        list_add_tail(&br_cfg->list, &new_configs);
    }

    cJSON_Delete(root);

    if(!ok)
    {
        free_configs(&new_configs);
        ERROR("Configuration file %s is invalid and was not loaded", path);
        return -1;
    }

    replace_configs(&new_configs);

    INFO("Loaded configuration from %s", path);
    return 0;
}

