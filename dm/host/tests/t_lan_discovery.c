// HTTP discovery's TXT rule (lan_discovery_linux.c, the Linux counterpart of lan_discovery.m): which advertised
// services this game contacts and accepts as peers. The same title, or another title whose control data lists a
// LocalCommunicationId this game's lists (Pokemon Scarlet and Violet, #3807); never another protocol version, a
// malformed record or this process. No network: the records are built in memory, and the control data is a file
// named by DM_CONTROL_NACP.
#include "../lan_discovery_linux.c"
#include <stdlib.h>

static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define SCARLET "0100A3D008C5C000"
#define VIOLET "01008F6008C5E000"
static const uint64_t SHARED = 0x0100a3d008c5c000ull, OTHER = 0x0100000000001234ull;

static AvahiStringList *make_txt(const char *ver, const char *id, const char *title, const char *lcid) {
    AvahiStringList *t = NULL;
    const char *kv[][2] = { { "txtvers", "1" }, { "nxproto", DM_LAN_PROTO }, { "nxver", ver }, { "nxid", id }, { "nxtitle", title },
                            { "path", DM_LAN_HTTP_PATH }, { "nxlcid", lcid } };
    for (size_t i = 0; i < sizeof kv / sizeof kv[0]; i++)
        if (kv[i][1]) t = g_ava.string_list_add_pair(t, kv[i][0], kv[i][1]);
    return t;
}
// This process plays the game `title`, whose control data lists `ids`
static void become(const char *id, const char *title, const uint64_t *ids, int n) {
    snprintf(g_id, sizeof g_id, "%s", id);
    snprintf(g_title, sizeof g_title, "%s", title);
    lcid_set(ids, n);
}
static int matches(AvahiStringList *txt, const char *name, const char *want_id, const char *want_title) {
    char id[17] = "", title[17] = "";
    int r = txt_match(txt, name, id, title);
    if (r && (strcmp(id, want_id) || strcmp(title, want_title))) return -1;
    return r;
}
static int answers(const char *json, const char *id, const char *title) {
    lan_svc k = { 0 };
    snprintf(k.id, sizeof k.id, "%s", id);
    snprintf(k.title, sizeof k.title, "%s", title);
    return answer_ok(json, strlen(json), &k);
}

static void check_control_data(void) {
    char dir[] = "/tmp/t_lan_discovery.XXXXXX", path[256];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/control.nacp", dir);
    static uint8_t nacp[0x4000];
    const uint64_t ids[LAN_LCID_MAX] = { SHARED, 0, UINT64_MAX, SHARED, OTHER, 0, 0, 0 };
    memcpy(nacp + LAN_NACP_LCID, ids, sizeof ids);
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(nacp, 1, sizeof nacp, f) == sizeof nacp);
    if (f) fclose(f);
    setenv("DM_CONTROL_NACP", path, 1);
    g_instance[0] = 0;
    ensure_instance();
    char want[24] = "";
    snprintf(want, sizeof want, "%s", DM_GAME_ID);
    for (char *p = want; *p; p++) if (*p >= 'a' && *p <= 'f') *p -= 'a' - 'A';
    CHECK(!strcmp(g_title, want));
    // unused (0) and AutoLocalCommunicationId (-1) entries are no network; each ID once, in order
    CHECK(g_nlcid == 2 && g_lcid[0] == SHARED && g_lcid[1] == OTHER);
    CHECK(!strcmp(g_lcid_text, "0100A3D008C5C000,0100000000001234"));
    // advertised as nxlcid beside the title
    char v[LAN_LCID_MAX * 17];
    AvahiStringList *ad = advert_txt();
    CHECK(txt_value(ad, "nxlcid", v, sizeof v) && !strcmp(v, g_lcid_text));
    CHECK(txt_value(ad, "nxtitle", v, sizeof v) && !strcmp(v, g_title));
    g_ava.string_list_free(ad);
    // an unused first entry stands for the program ID, as hle_ldn.c resolves AutoLocalCommunicationId
    char pid[17];
    snprintf(pid, sizeof pid, "%016llX", (unsigned long long)DM_GAME_PROGRAM_ID);
    const uint64_t later[LAN_LCID_MAX] = { 0, OTHER };
    memcpy(nacp + LAN_NACP_LCID, later, sizeof later);
    f = fopen(path, "wb");
    CHECK(f && fwrite(nacp, 1, sizeof nacp, f) == sizeof nacp);
    if (f) fclose(f);
    g_instance[0] = 0;
    ensure_instance();
    char want_list[40];
    snprintf(want_list, sizeof want_list, "%s,0100000000001234", pid);
    CHECK(g_nlcid == (DM_GAME_PROGRAM_ID == OTHER ? 1 : 2) && g_lcid[0] == DM_GAME_PROGRAM_ID);
    CHECK(DM_GAME_PROGRAM_ID == OTHER || !strcmp(g_lcid_text, want_list));
    // a short file is no control data: the program ID alone
    f = fopen(path, "wb");
    CHECK(f && fwrite(nacp, 1, LAN_NACP_LCID + 8, f) == LAN_NACP_LCID + 8);
    if (f) fclose(f);
    g_instance[0] = 0;
    ensure_instance();
    CHECK(g_nlcid == 1 && g_lcid[0] == DM_GAME_PROGRAM_ID && !strcmp(g_lcid_text, pid));
    ad = advert_txt();
    CHECK(txt_value(ad, "nxlcid", v, sizeof v) && !strcmp(v, pid));
    g_ava.string_list_free(ad);
    // with no control data at all, the same
    unlink(path);
    g_instance[0] = 0;
    ensure_instance();
    CHECK(g_nlcid == 1 && g_lcid[0] == DM_GAME_PROGRAM_ID);
    rmdir(dir);
    unsetenv("DM_CONTROL_NACP");
}

static void check_lcid_set(void) {
    const uint64_t eight[LAN_LCID_MAX] = { 1, 2, 3, 4, 5, 6, 7, 0xFEDCBA9876543210ull };
    lcid_set(eight, LAN_LCID_MAX);
    CHECK(g_nlcid == 8 && strlen(g_lcid_text) == 8 * 16 + 7);
    CHECK(!strcmp(g_lcid_text + 7 * 17, "FEDCBA9876543210"));
    lcid_set(NULL, 0);
    CHECK(g_nlcid == 0 && !g_lcid_text[0]);
}

static void check_match(void) {
    const uint64_t shared[] = { SHARED }, other[] = { OTHER }, both[] = { OTHER, SHARED };
    char ver[8];
    snprintf(ver, sizeof ver, "%d", DM_LAN_VERSION);
    const char *violet_id = "1111111111111111", *name = "nxnative-1111111111111111";

    // Violet advertises; Scarlet browses
    become(violet_id, VIOLET, shared, 1);
    AvahiStringList *violet = advert_txt();
    become("2222222222222222", SCARLET, shared, 1);
    CHECK(matches(violet, name, violet_id, VIOLET) == 1);              // one ID both list
    CHECK(matches(violet, "nxnative-1111111111111111 (2)", violet_id, VIOLET) == 1);
    become("2222222222222222", SCARLET, both, 2);
    CHECK(matches(violet, name, violet_id, VIOLET) == 1);              // any entry of either list
    become("2222222222222222", SCARLET, other, 1);
    CHECK(matches(violet, name, violet_id, VIOLET) == 0);              // no ID in common
    become("2222222222222222", SCARLET, NULL, 0);
    CHECK(matches(violet, name, violet_id, VIOLET) == 0);              // this game lists no ID
    become(violet_id, VIOLET, shared, 1);
    CHECK(matches(violet, name, violet_id, VIOLET) == 0);              // this process
    become("3333333333333333", VIOLET, NULL, 0);
    CHECK(matches(violet, name, violet_id, VIOLET) == 1);              // the same title needs no ID

    // Violet listing no ID advertises no nxlcid: only Violet meets it
    become(violet_id, VIOLET, NULL, 0);
    AvahiStringList *bare = advert_txt();
    become("2222222222222222", SCARLET, shared, 1);
    CHECK(matches(bare, name, violet_id, VIOLET) == 0);
    become("3333333333333333", VIOLET, shared, 1);
    CHECK(matches(bare, name, violet_id, VIOLET) == 1);

    // Records that share nothing, seen by Scarlet
    become("2222222222222222", SCARLET, shared, 1);
    const char nine[] = "0000000000000001,0000000000000002,0000000000000003,0000000000000004,0000000000000005,"
                        "0000000000000006,0000000000000007,0000000000000008,0100A3D008C5C000";   // one more ID than LAN_LCID_MAX
    const char *bad[] = { "0100a3d008c5c000", "0100A3D008C5C00", "0100A3D008C5C0000", "0100A3D008C5C000,", ",0100A3D008C5C000",
                          "0100A3D008C5C000,XYZ", "0100A3D008C5C000;0100000000001234", "0100A3D008C5C000 ", "", nine };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        AvahiStringList *t = make_txt(ver, violet_id, VIOLET, bad[i]);
        int r = matches(t, name, violet_id, VIOLET);
        if (r) fprintf(stderr, "FAIL nxlcid \"%s\" matched\n", bad[i]);
        CHECK(r == 0);
        g_ava.string_list_free(t);
    }
    AvahiStringList *eight = make_txt(ver, violet_id, VIOLET,
                           "0000000000000001,0000000000000002,0000000000000003,0000000000000004,0000000000000005,"
                           "0000000000000006,0000000000000007,0100A3D008C5C000");
    CHECK(matches(eight, name, violet_id, VIOLET) == 1);   // eight IDs
    g_ava.string_list_free(eight);
    AvahiStringList *lower = make_txt(ver, violet_id, "01008f6008c5e000", "0100A3D008C5C000");
    CHECK(matches(lower, name, violet_id, VIOLET) == 0);    // title not uppercase hex
    g_ava.string_list_free(lower);
    AvahiStringList *shortt = make_txt(ver, violet_id, "VIOLET", "0100A3D008C5C000");
    CHECK(matches(shortt, name, violet_id, VIOLET) == 0);
    g_ava.string_list_free(shortt);
    AvahiStringList *v2 = make_txt("2", violet_id, VIOLET, "0100A3D008C5C000");
    CHECK(matches(v2, name, violet_id, VIOLET) == 0);               // another version
    g_ava.string_list_free(v2);
    CHECK(matches(violet, "nxnative-4444444444444444", violet_id, VIOLET) == 0);   // name without the ID
    g_ava.string_list_free(violet);
    g_ava.string_list_free(bare);
}

// The slot a browsed service takes, then its resolve and its HTTP answer, as the discovery path runs them
static void check_slot(void) {
    const uint64_t shared[] = { SHARED };
    char ver[8], id[17], title[17];
    snprintf(ver, sizeof ver, "%d", DM_LAN_VERSION);
    become("2222222222222222", SCARLET, shared, 1);
    const char *name = "nxnative-1111111111111111";
    AvahiStringList *violet = make_txt(ver, "1111111111111111", VIOLET, "0100A3D008C5C000");
    CHECK(txt_match(violet, name, id, title) == 1);
    lan_svc k = { 0 };
    svc_admit(&k, name, id, title);
    CHECK(!strcmp(k.name, name) && !strcmp(k.id, "1111111111111111") && !strcmp(k.title, VIOLET));
    CHECK(svc_txt_same(&k, violet) == 1);
    AvahiStringList *other_title = make_txt(ver, "1111111111111111", "0100000000005678", "0100A3D008C5C000");
    CHECK(svc_txt_same(&k, other_title) == 0);   // another title now
    g_ava.string_list_free(other_title);
    AvahiStringList *no_share = make_txt(ver, "1111111111111111", VIOLET, "0100000000001234");
    CHECK(svc_txt_same(&k, no_share) == 0);   // no longer shares
    g_ava.string_list_free(no_share);
    char json[256];
    snprintf(json, sizeof json, "{\"proto\":\"%s\",\"version\":%d,\"instance\":\"1111111111111111\",\"title\":\"%s\"}", DM_LAN_PROTO, DM_LAN_VERSION, VIOLET);
    CHECK(answer_ok(json, strlen(json), &k) == 1);
    // the same title, as before
    become("3333333333333333", VIOLET, NULL, 0);
    AvahiStringList *same = make_txt(ver, "1111111111111111", VIOLET, NULL);
    lan_svc s = { 0 };
    CHECK(txt_match(same, name, id, title) == 1);
    svc_admit(&s, name, id, title);
    CHECK(svc_txt_same(&s, same) == 1);
    CHECK(answer_ok(json, strlen(json), &s) == 1);
    g_ava.string_list_free(violet);
    g_ava.string_list_free(same);
}

static void check_answer(void) {
    become("2222222222222222", SCARLET, NULL, 0);
    char json[256];
    snprintf(json, sizeof json, "{\"proto\":\"%s\",\"version\":%d,\"instance\":\"1111111111111111\",\"title\":\"%s\"}", DM_LAN_PROTO, DM_LAN_VERSION, VIOLET);
    CHECK(answers(json, "1111111111111111", VIOLET) == 1);      // repeats the TXT's title, another game's
    CHECK(answers(json, "1111111111111111", SCARLET) == 0);     // a title the TXT did not name
    CHECK(answers(json, "5555555555555555", VIOLET) == 0);
    snprintf(json, sizeof json, "{\"proto\":\"%s\",\"version\":%d,\"instance\":\"1111111111111111\",\"title\":\"%s\"}", DM_LAN_PROTO, DM_LAN_VERSION, SCARLET);
    CHECK(answers(json, "1111111111111111", VIOLET) == 0);
}

static void check_http(void) {
    become("2222222222222222", SCARLET, NULL, 0);
    // serve_reply over a socketpair: the endpoint's three answers
    const struct { const char *req; const char *want_status; } cases[] = {
        { "GET " DM_LAN_HTTP_PATH " HTTP/1.1", "200 OK" },
        { "GET /wrong HTTP/1.1", "404 Not Found" },
        { "HELLO", "400 Bad Request" },
        { "GET  " DM_LAN_HTTP_PATH " HTTP/1.1", "400 Bad Request" },   // a double space is four parts
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int sv[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        lan_in c = { 0 };
        c.fd = sv[0];
        serve_reply(&c, cases[i].req, strlen(cases[i].req));
        char resp[1024] = "";
        ssize_t r = recv(sv[1], resp, sizeof resp - 1, 0);
        CHECK(r > 0);
        char want[64];
        snprintf(want, sizeof want, "HTTP/1.1 %s\r\n", cases[i].want_status);
        CHECK(!strncmp(resp, want, strlen(want)));
        if (!strcmp(cases[i].want_status, "200 OK")) {
            CHECK(strstr(resp, "\"proto\":\"" DM_LAN_PROTO "\"") != NULL);
            CHECK(strstr(resp, "\"title\":\"" SCARLET "\"") != NULL);
            CHECK(strstr(resp, "\"version\":1") != NULL);
        }
        close(sv[0]);
        close(sv[1]);
    }
    // http_whole: whole at Content-Length, at close without one, never chunked, never an error status
    const char *full = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhelloEXTRA";
    const char *body;
    size_t blen;
    CHECK(http_whole(full, strlen(full), 0, &body, &blen) == 1 && blen == 5 && !memcmp(body, "hello", 5));
    const char *part = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhel";
    CHECK(http_whole(part, strlen(part), 0, &body, &blen) == 0);
    CHECK(http_whole(part, strlen(part), 1, &body, &blen) == 1 && body == NULL);
    const char *nocl = "HTTP/1.0 200 OK\r\nX-A: b\r\n\r\nabc";
    CHECK(http_whole(nocl, strlen(nocl), 1, &body, &blen) == 1 && blen == 3 && !memcmp(body, "abc", 3));
    const char *chunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
    CHECK(http_whole(chunked, strlen(chunked), 1, &body, &blen) == 1 && body == NULL);
    const char *err = "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\n{}";
    CHECK(http_whole(err, strlen(err), 1, &body, &blen) == 1 && body == NULL);
    const char *dup = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
    CHECK(http_whole(dup, strlen(dup), 1, &body, &blen) == 1 && body == NULL);
}

int main(void) {
    if (!lan_avahi_load()) { printf("t_lan_discovery: libavahi-client not loaded; skipped\n"); return 77; }
    check_control_data();
    check_lcid_set();
    check_match();
    check_slot();
    check_answer();
    check_http();
    printf("t_lan_discovery: %d/%d checks passed\n", g_checks - g_fails, g_checks);
    return g_fails != 0;
}
