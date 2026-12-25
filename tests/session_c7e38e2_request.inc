/* Frozen request parser and private helpers from c7e38e2:src/core/session.c.
 * Only the entry point is renamed; unchanged public helpers are linked
 * from the core. Keep this fixture independent of new feature parsing. */
static const struct { const char *name; MdCapability bit; } cap_table[] = {
    { "video", MD_CAP_VIDEO },
    { "agent", MD_CAP_AGENT },
    { "input", MD_CAP_INPUT },
    { "monitor", MD_CAP_MONITOR },
    { "clipboard", MD_CAP_CLIPBOARD },
};
#define CAP_TABLE_LEN (sizeof(cap_table) / sizeof(cap_table[0]))

static bool cap_string_to_bit(const char *name, MdCapability *bit_out) {
    if (!name || !bit_out)
        return false;

    for (size_t j = 0; j < CAP_TABLE_LEN; j++) {
        if (strcmp(name, cap_table[j].name) == 0) {
            *bit_out = cap_table[j].bit;
            return true;
        }
    }
    return false;
}

static int parse_capability_array(cJSON *caps, uint32_t *out_caps) {
    if (!out_caps)
        return -1;

    *out_caps = 0;
    if (!caps)
        return 0;
    if (!cJSON_IsArray(caps))
        return -1;

    int count = cJSON_GetArraySize(caps);
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(caps, i);
        if (!cJSON_IsString(item))
            return -1;

        MdCapability bit;
        if (!cap_string_to_bit(item->valuestring, &bit))
            return -1;
        *out_caps |= bit;
    }
    return 0;
}

static bool is_request_id(const char *s) {
    if (!s || strlen(s) != MD_SESSION_REQUEST_ID_LEN) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
    return true;
}

/* Absent: 0. Present and valid: 1. Present and invalid: -1. */
static int parse_request_id(cJSON *root, char out[MD_SESSION_REQUEST_ID_LEN + 1]) {
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
    if (!id) return 0;
    if (!cJSON_IsString(id) || !is_request_id(id->valuestring)) return -1;
    memcpy(out, id->valuestring, MD_SESSION_REQUEST_ID_LEN + 1);
    return 1;
}

static int parse_fips_node(cJSON *root, char out[MD_SESSION_FIPS_NODE_MAX]) {
    cJSON *node = cJSON_GetObjectItemCaseSensitive(root, "fips_node");
    if (!node) return 0;
    if (!cJSON_IsString(node) || !md_session_fips_node_valid(node->valuestring)) return -1;
    snprintf(out, MD_SESSION_FIPS_NODE_MAX, "%s", node->valuestring);
    return 1;
}

/* Integral unix seconds within the exactly representable JSON range. */
static int parse_unix_time(const cJSON *root, const char *key, int64_t *out) {
    cJSON *t = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!t) return 0;
    if (!cJSON_IsNumber(t) || t->valuedouble < 1 ||
        t->valuedouble > 9007199254740991.0 ||
        t->valuedouble != (double)(int64_t)t->valuedouble)
        return -1;
    *out = (int64_t)t->valuedouble;
    return 1;
}

static int clipboard_read(const cJSON *root,uint8_t *out) {
    *out=0; const cJSON *p=NULL,*item;
    cJSON_ArrayForEach(item,root) if (item->string && !strcmp(item->string,"clipboard")) {
        if (p) return -1; p=item;
    }
    if (!p) return 0;
    int d=cJSON_IsString(p) ? md_clipboard_directions_parse(p->valuestring) : -1;
    if (d<0) return -1; *out=(uint8_t)d; return 0;
}
static int read_optional_flag(const cJSON *root, const char *name, bool *out) {
    const cJSON *value = NULL, *item;
    cJSON_ArrayForEach(item, root) {
        if (!item->string || strcmp(item->string, name)) continue;
        if (value || !cJSON_IsBool(item)) return -1;
        value = item;
    }
    *out = cJSON_IsTrue(value);
    return 0;
}

static int legacy_request_from_json(const char *json, MdSessionRequest *out) {
    if (!out || !md_session_json_strings_safe(json)) return -1;
    memset(out, 0, sizeof(*out));

    cJSON *root = cJSON_ParseWithOpts(json,NULL,true);
    if (!root) return -1;

    /* Verify type */
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "session_request") != 0) {
        cJSON_Delete(root);
        return -1;
    }

    if (read_optional_flag(root, "startup_wait", &out->startup_wait) ||
        read_optional_flag(root, "live_grants", &out->live_grants) ||
        read_optional_flag(root, "input_edges", &out->input_edges) || clipboard_read(root,&out->clipboard_directions)) { cJSON_Delete(root); return -1; }
    if (md_quality_read(root, &out->quality, &out->quality_present)) {
        cJSON_Delete(root); return -1;
    }

    cJSON *output=cJSON_GetObjectItemCaseSensitive(root,"output");
    if (output) {
        if (!cJSON_IsString(output) || strlen(output->valuestring)>=sizeof(out->output) ||
            !md_capture_output_id_valid(output->valuestring) || strstr(json,"\\u0000")) {
            cJSON_Delete(root); return -1;
        }
        strcpy(out->output,output->valuestring);
    }
    /* Correlation fields are optional on the wire (so a legacy request
     * parses and can be reported) but strictly typed when present. */
    if (parse_request_id(root, out->request_id) < 0 ||
        parse_unix_time(root, "issued_at", &out->issued_at) < 0 ||
        parse_unix_time(root, "expires_at", &out->expires_at) < 0) {
        cJSON_Delete(root);
        memset(out, 0, sizeof(*out));
        return -1;
    }

    cJSON *tls = cJSON_GetObjectItemCaseSensitive(root, "stream_tls");
    if (tls && (!cJSON_IsString(tls) || strcmp(tls->valuestring, "tls13-sha256"))) {
        cJSON_Delete(root);
        return -1;
    }
    out->stream_tls = tls != NULL;

    /* capabilities */
    cJSON *caps = cJSON_GetObjectItem(root, "capabilities");
    if (parse_capability_array(caps, &out->capabilities) < 0) {
        cJSON_Delete(root);
        return -1;
    }

    /* tree_format */
    cJSON *tf = cJSON_GetObjectItem(root, "tree_format");
    if (cJSON_IsString(tf) && strcmp(tf->valuestring, "compact") == 0)
        out->tree_format = MD_TREE_FORMAT_COMPACT;
    else
        out->tree_format = MD_TREE_FORMAT_JSON;

    /* fips_addr */
    cJSON *addr = cJSON_GetObjectItem(root, "fips_addr");
    if (cJSON_IsString(addr)) {
        strncpy(out->fips_addr, addr->valuestring, sizeof(out->fips_addr) - 1);
        out->fips_addr[sizeof(out->fips_addr) - 1] = '\0';
    }

    if (parse_fips_node(root, out->fips_node) < 0) {
        cJSON_Delete(root);
        memset(out, 0, sizeof(*out));
        return -1;
    }

    cJSON_Delete(root);
    return 0;
}
