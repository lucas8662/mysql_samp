// End-to-end test of the shipped plugin binary against a real MySQL/MariaDB
// server. The binary is loaded with dlopen() exactly like the SA-MP/open.mp
// server does, and a minimal fake AMX drives the natives and receives the
// callbacks through ProcessTick().
//
// Usage: mysql_integration ./bin/mysql.so   (or: ctest -L integration)
// Server comes from MYSQL_TEST_HOST, MYSQL_TEST_PORT, MYSQL_TEST_USER,
// MYSQL_TEST_PASSWORD and MYSQL_TEST_DATABASE; without MYSQL_TEST_HOST the
// test exits with 77, which ctest reports as skipped.
#include <fstream>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include <dlfcn.h>
#include "sdk/amx/amx.h"
#include "sdk/plugincommon.h"

using std::string;
using std::vector;

static int failures;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)
#define REQUIRE(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

// ---------------------------------------------------------------------------
// Fake AMX: one flat cell heap addressed by byte offset, like a real data
// segment. Address 0 is reserved so that it never looks like a valid string.
// ---------------------------------------------------------------------------
static vector<cell> heap(1 << 21);
static size_t heapTop = 1;

static cell Alloc(size_t cells)
{
    REQUIRE(heapTop + cells < heap.size());
    const cell addr = static_cast<cell>(heapTop * sizeof(cell));
    heapTop += cells;
    return addr;
}
static cell *Phys(cell addr) { return &heap[addr / sizeof(cell)]; }
static cell Str(const string &s)
{
    const cell addr = Alloc(s.size() + 1);
    cell *p = Phys(addr);
    for (size_t i = 0; i != s.size(); ++i) p[i] = static_cast<unsigned char>(s[i]);
    p[s.size()] = 0;
    return addr;
}
static string ReadStr(cell addr)
{
    string out;
    for (const cell *p = Phys(addr); *p; ++p) out += static_cast<char>(*p);
    return out;
}
static cell Ref(cell value) { const cell addr = Alloc(1); *Phys(addr) = value; return addr; }
static cell FloatBits(float f) { cell c; std::memcpy(&c, &f, sizeof c); return c; }
static float BitsFloat(cell c) { float f; std::memcpy(&f, &c, sizeof f); return f; }

static int AMXAPI FakeGetAddr(AMX *, cell addr, cell **phys) { *phys = Phys(addr); return AMX_ERR_NONE; }
static int AMXAPI FakeStrLen(const cell *s, int *len) { int n = 0; while (s[n]) ++n; *len = n; return AMX_ERR_NONE; }
static int AMXAPI FakeGetString(char *dest, const cell *src, int, size_t size)
{
    size_t i = 0;
    while (i + 1 < size && src[i]) { dest[i] = static_cast<char>(src[i]); ++i; }
    if (size) dest[i] = 0;
    return AMX_ERR_NONE;
}
static int AMXAPI FakeSetString(cell *dest, const char *src, int, int, size_t size)
{
    size_t i = 0;
    while (i + 1 < size && src[i]) { dest[i] = static_cast<unsigned char>(src[i]); ++i; }
    if (size) dest[i] = 0;
    return AMX_ERR_NONE;
}

// Callback dispatch. Pushed values arrive last argument first.
typedef std::function<void(const vector<cell> &)> Handler;
static vector<string> publicNames;
static vector<Handler> publicHandlers;
static vector<cell> pushed;
static std::map<string, AMX_NATIVE> natives;

static void Public(const string &name, Handler handler)
{
    publicNames.push_back(name);
    publicHandlers.push_back(handler);
}
static int AMXAPI FakeFindPublic(AMX *, const char *name, int *index)
{
    for (size_t i = 0; i != publicNames.size(); ++i)
        if (publicNames[i] == name) { *index = static_cast<int>(i); return AMX_ERR_NONE; }
    return AMX_ERR_NOTFOUND;
}
static int AMXAPI FakePush(AMX *, cell value) { pushed.push_back(value); return AMX_ERR_NONE; }
static int AMXAPI FakePushString(AMX *, cell *amx_addr, cell **phys, const char *s, int, int)
{
    const cell addr = Str(s);
    if (amx_addr) *amx_addr = addr;
    if (phys) *phys = Phys(addr);
    pushed.push_back(addr);
    return AMX_ERR_NONE;
}
static int AMXAPI FakePushArray(AMX *, cell *amx_addr, cell **phys, const cell array[], int numcells)
{
    const cell addr = Alloc(numcells);
    std::memcpy(Phys(addr), array, numcells * sizeof(cell));
    if (amx_addr) *amx_addr = addr;
    if (phys) *phys = Phys(addr);
    pushed.push_back(addr);
    return AMX_ERR_NONE;
}
static int AMXAPI FakeRelease(AMX *, cell addr) { heapTop = addr / sizeof(cell); return AMX_ERR_NONE; }
static int AMXAPI FakeExec(AMX *, cell *retval, int index)
{
    vector<cell> args(pushed.rbegin(), pushed.rend());
    pushed.clear();
    publicHandlers.at(index)(args);
    if (retval) *retval = 1;
    return AMX_ERR_NONE;
}
static int AMXAPI FakeRegister(AMX *, const AMX_NATIVE_INFO *list, int number)
{
    for (int i = 0; (number < 0 || i < number) && list[i].name != NULL; ++i)
        natives[list[i].name] = list[i].func;
    return AMX_ERR_NONE;
}
static void FakeLogprintf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::putchar('\n');
}

static AMX amx;

// Calls a native the way the AMX does: params[0] holds the argument byte count.
static cell Call(const char *name, std::initializer_list<cell> args)
{
    auto it = natives.find(name);
    REQUIRE(it != natives.end());
    vector<cell> params;
    params.push_back(static_cast<cell>(args.size() * sizeof(cell)));
    params.insert(params.end(), args.begin(), args.end());
    return it->second(&amx, params.data());
}

static void (PLUGIN_CALL *processTick)();

// Runs server ticks until the predicate holds, failing after the timeout.
static bool TickUntil(std::function<bool()> done, int timeoutMs = 20000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline) return false;
        processTick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

static string Env(const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    return value != NULL && *value ? value : fallback;
}

int main(int argc, char **argv)
{
    if (argc != 2) { std::fprintf(stderr, "usage: %s <plugin.so>\n", argv[0]); return 2; }
    if (std::getenv("MYSQL_TEST_HOST") == NULL)
    {
        std::puts("MYSQL_TEST_HOST is not set; skipping live database tests");
        return 77; // ctest SKIP_RETURN_CODE
    }
    void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!plugin) { std::fprintf(stderr, "%s\n", dlerror()); return 1; }

    typedef bool (PLUGIN_CALL *Load_t)(void **);
    typedef void (PLUGIN_CALL *Unload_t)();
    typedef int (PLUGIN_CALL *AmxLoad_t)(AMX *);
    Load_t load = reinterpret_cast<Load_t>(dlsym(plugin, "Load"));
    Unload_t unload = reinterpret_cast<Unload_t>(dlsym(plugin, "Unload"));
    AmxLoad_t amxLoad = reinterpret_cast<AmxLoad_t>(dlsym(plugin, "AmxLoad"));
    AmxLoad_t amxUnload = reinterpret_cast<AmxLoad_t>(dlsym(plugin, "AmxUnload"));
    processTick = reinterpret_cast<void (PLUGIN_CALL *)()>(dlsym(plugin, "ProcessTick"));
    REQUIRE(load && unload && amxLoad && amxUnload && processTick);

    static void *exports[64] = {};
    exports[PLUGIN_AMX_EXPORT_GetAddr] = reinterpret_cast<void *>(&FakeGetAddr);
    exports[PLUGIN_AMX_EXPORT_StrLen] = reinterpret_cast<void *>(&FakeStrLen);
    exports[PLUGIN_AMX_EXPORT_GetString] = reinterpret_cast<void *>(&FakeGetString);
    exports[PLUGIN_AMX_EXPORT_SetString] = reinterpret_cast<void *>(&FakeSetString);
    exports[PLUGIN_AMX_EXPORT_FindPublic] = reinterpret_cast<void *>(&FakeFindPublic);
    exports[PLUGIN_AMX_EXPORT_Push] = reinterpret_cast<void *>(&FakePush);
    exports[PLUGIN_AMX_EXPORT_PushString] = reinterpret_cast<void *>(&FakePushString);
    exports[PLUGIN_AMX_EXPORT_PushArray] = reinterpret_cast<void *>(&FakePushArray);
    exports[PLUGIN_AMX_EXPORT_Release] = reinterpret_cast<void *>(&FakeRelease);
    exports[PLUGIN_AMX_EXPORT_Exec] = reinterpret_cast<void *>(&FakeExec);
    exports[PLUGIN_AMX_EXPORT_Register] = reinterpret_cast<void *>(&FakeRegister);
    static void *data[256] = {};
    data[PLUGIN_DATA_LOGPRINTF] = reinterpret_cast<void *>(&FakeLogprintf);
    data[PLUGIN_DATA_AMX_EXPORTS] = exports;

    REQUIRE(load(data));
    REQUIRE(amxLoad(&amx) == AMX_ERR_NONE);
    Call("mysql_log", { 1 | 2, 1 }); // LOG_ERROR | LOG_WARNING, text log

    // --- unreachable server ----------------------------------------------
    // The main, query and pool connections all fail at once and log from
    // their own threads; the handle must still close cleanly.
    {
        const cell bad = Call("mysql_connect", { Str("127.0.0.1"), Str("nobody"), Str("nothing"), Str("x"),
            1 /* closed port */, 0 /* no auto-reconnect */, 2 });
        REQUIRE(bad > 0);
        CHECK(Call("mysql_errno", { bad }) != 0);
        for (int i = 0; i != 50; ++i) // let the worker threads attempt their connections
        {
            processTick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(Call("mysql_close", { bad }) == 1);
    }

    // --- connect -----------------------------------------------------------
    const string host = Env("MYSQL_TEST_HOST", "127.0.0.1");
    const int port = std::atoi(Env("MYSQL_TEST_PORT", "3306").c_str());
    const cell h = Call("mysql_connect", { Str(host), Str(Env("MYSQL_TEST_USER", "root")),
        Str(Env("MYSQL_TEST_DATABASE", "samp_test")), Str(Env("MYSQL_TEST_PASSWORD", "")),
        port, 1, 2 });
    REQUIRE(h > 0);
    if (Call("mysql_errno", { h }) != 0)
    {
        const cell buf = Alloc(256);
        Call("mysql_error", { buf, h, 256 });
        std::fprintf(stderr, "connection failed: %s\n", ReadStr(buf).c_str());
        Call("mysql_close", { h });
        amxUnload(&amx);
        unload();
        return 1;
    }
    const cell buf = Alloc(512);
    Call("mysql_get_charset", { buf, h, 512 });
    std::printf("connected to %s:%d, charset %s\n", host.c_str(), port, ReadStr(buf).c_str());

    // --- unthreaded queries -----------------------------------------------
    Call("mysql_query", { h, Str("DROP TABLE IF EXISTS it_test"), 0 });
    Call("mysql_query", { h, Str("CREATE TABLE it_test (id INT AUTO_INCREMENT PRIMARY KEY, "
        "name VARCHAR(64) NOT NULL, score FLOAT NOT NULL) ENGINE=InnoDB"), 0 });
    CHECK(Call("mysql_errno", { h }) == 0);

    // --- mysql_format: %e escaping, %d and %f ------------------------------
    Call("mysql_format", { h, buf, 512, Str("INSERT INTO it_test (name, score) VALUES ('%e', %f) /* %d */"),
        Str("O'Brien"), Ref(FloatBits(1.5f)), Ref(7) });
    const string insert = ReadStr(buf);
    CHECK(insert.find("'O\\'Brien'") != string::npos);
    CHECK(insert.find("/* 7 */") != string::npos);

    // --- threaded query with callback arguments ----------------------------
    int insertCalls = 0;
    Public("OnInsert", [&](const vector<cell> &a) {
        ++insertCalls;
        CHECK(a.size() == 2 && a[0] == 42 && ReadStr(a[1]) == "tag");
        CHECK(Call("cache_insert_id", { h }) == 1);
        CHECK(Call("cache_affected_rows", { h }) == 1);
    });
    CHECK(Call("mysql_tquery", { h, Str(insert), Str("OnInsert"), Str("ds"), Ref(42), Str("tag") }) == 1);
    CHECK(TickUntil([&] { return insertCalls == 1; }));

    int selectCalls = 0;
    Public("OnSelect", [&](const vector<cell> &) {
        ++selectCalls;
        CHECK(Call("cache_get_row_count", { h }) == 1);
        CHECK(Call("cache_get_field_count", { h }) == 3);
        const cell dest = Alloc(64);
        Call("cache_get_field_content", { 0, Str("name"), dest, h, 64 });
        CHECK(ReadStr(dest) == "O'Brien");
        CHECK(Call("cache_get_row_int", { 0, 0, h }) == 1);
        CHECK(std::fabs(BitsFloat(Call("cache_get_row_float", { 0, 2, h })) - 1.5f) < 1e-6f);
    });
    CHECK(Call("mysql_tquery", { h, Str("SELECT id, name, score FROM it_test"), Str("OnSelect"), Str("") }) == 1);
    CHECK(TickUntil([&] { return selectCalls == 1; }));

    // --- R41-style getters: NULL detection, error returns, field types ------
    int valueCalls = 0;
    Public("OnValues", [&](const vector<cell> &) {
        ++valueCalls;
        CHECK(Call("cache_is_any_active", {}) == 1);
        const cell dest = Alloc(64);
        const cell ref = Ref(-5);

        // id (INT), name (VARCHAR), score (FLOAT), nothing (NULL), literal ('NULL')
        CHECK(Call("cache_get_value_index_int", { 0, 0, ref }) == 1 && *Phys(ref) == 1);
        CHECK(Call("cache_get_value_name_int", { 0, Str("id"), ref }) == 1 && *Phys(ref) == 1);
        CHECK(Call("cache_get_value_index_float", { 0, 2, ref }) == 1 && std::fabs(BitsFloat(*Phys(ref)) - 1.5f) < 1e-6f);
        CHECK(Call("cache_get_value_name_float", { 0, Str("score"), ref }) == 1 && std::fabs(BitsFloat(*Phys(ref)) - 1.5f) < 1e-6f);
        CHECK(Call("cache_get_value_index", { 0, 1, dest, 64 }) == 1 && ReadStr(dest) == "O'Brien");
        CHECK(Call("cache_get_value_name", { 0, Str("name"), dest, 64 }) == 1 && ReadStr(dest) == "O'Brien");

        // R39-style bool: non-zero number is true; NULL/text/unknown are false
        CHECK(Call("cache_get_field_content_bool", { 0, Str("id"), h }) == 1);
        CHECK(Call("cache_get_field_content_bool", { 0, Str("flag_off"), h }) == 0);
        CHECK(Call("cache_get_field_content_bool", { 0, Str("flag_big"), h }) == 1);
        CHECK(Call("cache_get_field_content_bool", { 0, Str("nothing"), h }) == 0);
        CHECK(Call("cache_get_field_content_bool", { 0, Str("name"), h }) == 0);
        CHECK(Call("cache_get_field_content_bool", { 0, Str("missing"), h }) == 0);
        CHECK(Call("cache_get_row_bool", { 0, 0, h }) == 1);
        CHECK(Call("cache_get_row_bool", { 0, 5, h }) == 0);
        CHECK(Call("cache_get_row_bool", { 0, 6, h }) == 1);
        CHECK(Call("cache_get_row_bool", { 0, 3, h }) == 0);
        CHECK(Call("cache_get_row_bool", { 0, 1, h }) == 0);
        CHECK(Call("cache_get_row_bool", { 0, 7, h }) == 0);
        CHECK(Call("cache_get_row_bool", { 1, 0, h }) == 0);

        // SQL NULL vs. the text 'NULL'
        *Phys(ref) = -5;
        CHECK(Call("cache_is_value_name_null", { 0, Str("nothing"), ref }) == 1 && *Phys(ref) == 1);
        CHECK(Call("cache_is_value_index_null", { 0, 4, ref }) == 1 && *Phys(ref) == 0);
        CHECK(Call("cache_get_value_name", { 0, Str("literal"), dest, 64 }) == 1 && ReadStr(dest) == "NULL");
        CHECK(Call("cache_is_value_index_null", { 0, 0, ref }) == 1 && *Phys(ref) == 0);

        // failures return 0 and leave the destination untouched
        *Phys(ref) = -5;
        CHECK(Call("cache_get_value_name_int", { 0, Str("nothing"), ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_get_value_name_int", { 0, Str("name"), ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_get_value_name_int", { 0, Str("missing"), ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_get_value_index_int", { 1, 0, ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_get_value_index_float", { 0, 7, ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_is_value_index_null", { 0, -1, ref }) == 0 && *Phys(ref) == -5);
        CHECK(Call("cache_get_value_index", { -1, 0, dest, 64 }) == 0);

        CHECK(Call("cache_get_field_type", { 0 }) == 3);   // MYSQL_TYPE_LONG
        CHECK(Call("cache_get_field_type", { 1 }) == 253); // MYSQL_TYPE_VAR_STRING
        CHECK(Call("cache_get_field_type", { 2 }) == 4);   // MYSQL_TYPE_FLOAT
        CHECK(Call("cache_get_field_type", { 7 }) == -1);

        // unset_active detaches the cache; the callback result is still freed
        CHECK(Call("cache_unset_active", {}) == 1);
        CHECK(Call("cache_is_any_active", {}) == 0);
        CHECK(Call("cache_get_value_index_int", { 0, 0, ref }) == 0);
        CHECK(Call("cache_get_field_type", { 0 }) == -1);
    });
    CHECK(Call("mysql_tquery", { h, Str("SELECT id, name, score, NULL AS nothing, 'NULL' AS literal, 0 AS flag_off, 5 AS flag_big FROM it_test"),
        Str("OnValues"), Str("") }) == 1);
    CHECK(TickUntil([&] { return valueCalls == 1; }));
    CHECK(Call("cache_is_any_active", {}) == 0);

    // --- errors reach OnQueryError ----------------------------------------
    int errorCalls = 0, lastErrorId = 0;
    string lastErrorCallback;
    cell lastErrorHandle = 0;
    Public("OnQueryError", [&](const vector<cell> &a) {
        ++errorCalls;
        CHECK(a.size() == 5);
        lastErrorId = a.at(0);
        lastErrorCallback = ReadStr(a.at(2));
        lastErrorHandle = a.at(4);
    });
    Call("mysql_tquery", { h, Str("SELECT * FROM it_missing_table"), Str("OnSelect"), Str("") });
    CHECK(TickUntil([&] { return errorCalls == 1; }));
    CHECK(lastErrorId == 1146); // ER_NO_SUCH_TABLE
    CHECK(lastErrorCallback == "OnSelect");
    CHECK(lastErrorHandle == h);
    CHECK(selectCalls == 1);

    // --- parallel queries over the connection pool -------------------------
    int poolCalls = 0;
    Public("OnPool", [&](const vector<cell> &) { ++poolCalls; });
    for (int i = 0; i != 20; ++i)
        CHECK(Call("mysql_pquery", { h, Str("INSERT INTO it_test (name, score) VALUES ('pool', 0)"), Str("OnPool"), Str("") }) == 1);
    CHECK(TickUntil([&] { return poolCalls == 20; }));

    // --- a slow pquery does not hold back the rest of the pool --------------
    // With round-robin the second fast query was assigned to the connection
    // busy with SLEEP(2); the shared queue lets the free connection take both.
    {
        int slowDone = 0, fastDone = 0, fastBeforeSlow = 0;
        Public("OnPoolSlow", [&](const vector<cell> &) { ++slowDone; });
        Public("OnPoolFast", [&](const vector<cell> &) { ++fastDone; if (slowDone == 0) ++fastBeforeSlow; });
        CHECK(Call("mysql_pquery", { h, Str("SELECT SLEEP(2)"), Str("OnPoolSlow"), Str("") }) == 1);
        CHECK(Call("mysql_pquery", { h, Str("SELECT 1"), Str("OnPoolFast"), Str("") }) == 1);
        CHECK(Call("mysql_pquery", { h, Str("SELECT 2"), Str("OnPoolFast"), Str("") }) == 1);
        CHECK(TickUntil([&] { return slowDone == 1 && fastDone == 2; }));
        CHECK(fastBeforeSlow == 2);
    }

    // --- pool_size = 0: pquery falls back to the threaded connection -------
    // It shares the tquery queue, so the order with tquery is kept.
    {
        // Same credentials as h: without this the existing handle comes back.
        Call("mysql_option", { 0 /* DUPLICATE_CONNECTIONS */, 1 });
        const cell np = Call("mysql_connect", { Str(host), Str(Env("MYSQL_TEST_USER", "root")),
            Str(Env("MYSQL_TEST_DATABASE", "samp_test")), Str(Env("MYSQL_TEST_PASSWORD", "")),
            port, 1, 0 });
        Call("mysql_option", { 0 /* DUPLICATE_CONNECTIONS */, 0 });
        REQUIRE(np > 0 && np != h);
        vector<cell> order;
        Public("OnNoPool", [&](const vector<cell> &args) { order.push_back(args.at(0)); });
        CHECK(Call("mysql_tquery", { np, Str("SELECT 1"), Str("OnNoPool"), Str("d"), Ref(1) }) == 1);
        CHECK(Call("mysql_pquery", { np, Str("SELECT SLEEP(0.2)"), Str("OnNoPool"), Str("d"), Ref(2) }) == 1);
        CHECK(Call("mysql_tquery", { np, Str("SELECT 3"), Str("OnNoPool"), Str("d"), Ref(3) }) == 1);
        CHECK(Call("mysql_pquery", { np, Str("SELECT 4"), Str("OnNoPool"), Str("d"), Ref(4) }) == 1);
        CHECK(TickUntil([&] { return order.size() == 4; }));
        CHECK((order == vector<cell>{ 1, 2, 3, 4 }));
        CHECK(Call("mysql_close", { np }) == 1);
    }

    // --- several result sets: CALL and multi_statements ----------------------
    {
        Call("mysql_query", { h, Str("DROP PROCEDURE IF EXISTS it_proc"), 0 });
        Call("mysql_query", { h, Str("CREATE PROCEDURE it_proc() BEGIN SELECT 1 AS a; SELECT 'x' AS b, 2 AS c UNION ALL SELECT 'y', 3; END"), 0 });
        CHECK(Call("mysql_errno", { h }) == 0);

        int procCalls = 0;
        Public("OnProc", [&](const vector<cell> &) {
            ++procCalls;
            const cell count = Ref(0), value = Ref(0), dest = Alloc(16);
            // two SELECTs plus the CALL status
            CHECK(Call("cache_get_result_count", { count }) == 1 && *Phys(count) == 3);
            CHECK(Call("cache_get_row_count", { h }) == 1 && Call("cache_get_field_count", { h }) == 1);
            CHECK(Call("cache_set_result", { 1 }) == 1);
            CHECK(Call("cache_get_row_count", { h }) == 2 && Call("cache_get_field_count", { h }) == 2);
            CHECK(Call("cache_get_value_name", { 1, Str("b"), dest, 16 }) == 1 && ReadStr(dest) == "y");
            CHECK(Call("cache_get_value_index_int", { 1, 1, value }) == 1 && *Phys(value) == 3);
            CHECK(Call("cache_set_result", { 3 }) == 0 && Call("cache_set_result", { -1 }) == 0);
            CHECK(Call("cache_get_row_count", { h }) == 2); // a bad index keeps the selection
            // a saved cache keeps every result
            const cell saved = Call("cache_save", { h });
            CHECK(saved > 0);
            CHECK(Call("cache_set_result", { 0 }) == 1);
            CHECK(Call("cache_get_value_index_int", { 0, 0, value }) == 1 && *Phys(value) == 1);
            CHECK(Call("cache_delete", { saved, h }) == 1);
        });
        CHECK(Call("mysql_tquery", { h, Str("CALL it_proc()"), Str("OnProc"), Str("") }) == 1);
        CHECK(TickUntil([&] { return procCalls == 1; }));

        // Without multi_statements the server rejects two statements at once.
        const int errorsBefore = errorCalls;
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1; SELECT 2"), Str("OnProc"), Str("") }) == 1);
        CHECK(TickUntil([&] { return errorCalls == errorsBefore + 1; }));
        CHECK(lastErrorId == 1064 && procCalls == 1); // ER_PARSE_ERROR

        Call("mysql_option", { 0 /* DUPLICATE_CONNECTIONS */, 1 });
        Call("mysql_option", { 2 /* MULTI_STATEMENTS */, 1 });
        const cell ms = Call("mysql_connect", { Str(host), Str(Env("MYSQL_TEST_USER", "root")),
            Str(Env("MYSQL_TEST_DATABASE", "samp_test")), Str(Env("MYSQL_TEST_PASSWORD", "")),
            port, 1, 1 });
        Call("mysql_option", { 2 /* MULTI_STATEMENTS */, 0 });
        Call("mysql_option", { 0 /* DUPLICATE_CONNECTIONS */, 0 });
        REQUIRE(ms > 0 && ms != h);

        int multiCalls = 0;
        Public("OnMulti", [&](const vector<cell> &a) {
            ++multiCalls;
            const cell count = Ref(0), value = Ref(0);
            CHECK(Call("cache_get_result_count", { count }) == 1);
            if (a.at(0) == 1)
            {
                // SELECT, UPDATE, SELECT: the UPDATE status sits in the middle
                CHECK(*Phys(count) == 3);
                CHECK(Call("cache_set_result", { 1 }) == 1);
                CHECK(Call("cache_get_field_count", { ms }) == 0 && Call("cache_affected_rows", { ms }) == 1);
                CHECK(Call("cache_set_result", { 2 }) == 1);
                CHECK(Call("cache_get_value_name_int", { 0, Str("c"), value }) == 1 && *Phys(value) == 3);
            }
            else
                CHECK(*Phys(count) == 1);
        });
        CHECK(Call("mysql_tquery", { ms, Str("SELECT 1 AS a; UPDATE it_test SET score = score + 1 WHERE id = 1; SELECT 2 AS b, 3 AS c"),
            Str("OnMulti"), Str("d"), Ref(1) }) == 1);
        CHECK(Call("mysql_pquery", { ms, Str("SELECT 1"), Str("OnMulti"), Str("d"), Ref(2) }) == 1);
        CHECK(TickUntil([&] { return multiCalls == 2; }));

        // A later statement failing reaches OnQueryError, not the callback,
        // and the connection stays usable afterwards.
        const int errorsBefore2 = errorCalls;
        CHECK(Call("mysql_tquery", { ms, Str("SELECT 1; SELECT * FROM it_missing_table; SELECT 3"), Str("OnMulti"), Str("d"), Ref(3) }) == 1);
        CHECK(Call("mysql_tquery", { ms, Str("SELECT 4"), Str("OnMulti"), Str("d"), Ref(4) }) == 1);
        CHECK(TickUntil([&] { return multiCalls == 3; }));
        CHECK(errorCalls == errorsBefore2 + 1 && lastErrorId == 1146 && lastErrorCallback == "OnMulti" && lastErrorHandle == ms);

        // mysql_query keeps every result as well
        const cell cache = Call("mysql_query", { ms, Str("SELECT 1; SELECT 2"), 1 });
        CHECK(cache > 0);
        CHECK(Call("cache_set_active", { cache, ms }) == 1);
        const cell count = Ref(0);
        CHECK(Call("cache_get_result_count", { count }) == 1 && *Phys(count) == 2);
        CHECK(Call("cache_delete", { cache, ms }) == 1);
        CHECK(Call("mysql_close", { ms }) == 1);
        Call("mysql_query", { h, Str("DROP PROCEDURE it_proc"), 0 });
    }

    // --- arrays and booleans as callback arguments --------------------------
    {
        int arrayCalls = 0;
        Public("OnArray", [&](const vector<cell> &a) {
            ++arrayCalls;
            REQUIRE(a.size() == 5);
            const cell *array = Phys(a[0]);
            CHECK(array[0] == 10 && array[1] == 20 && array[2] == 30);
            CHECK(a[1] == 3 && ReadStr(a[2]) == "tag" && a[3] == 1 && a[4] == 7);
        });
        const cell array = Alloc(3);
        Phys(array)[0] = 10; Phys(array)[1] = 20; Phys(array)[2] = 30;
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("adsbi"),
            array, Ref(3), Str("tag"), Ref(1), Ref(7) }) == 1);
        Phys(array)[0] = 99; // the plugin keeps its own copy
        CHECK(TickUntil([&] { return arrayCalls == 1; }));

        int emptyCalls = 0;
        Public("OnEmptyArray", [&](const vector<cell> &a) { ++emptyCalls; CHECK(a.size() == 2 && a[1] == 0); });
        CHECK(Call("mysql_pquery", { h, Str("SELECT 1"), Str("OnEmptyArray"), Str("ad"), array, Ref(0) }) == 1);
        CHECK(TickUntil([&] { return emptyCalls == 1; }));

        // 'a' needs a size right after it, within limits
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("a"), array }) == 0);
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("as"), array, Str("x") }) == 0);
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("ad"), array, Ref(-1) }) == 0);
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("ad"), array, Ref(70000) }) == 0);
        CHECK(Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnArray"), Str("dd"), Ref(1) }) == 0);
        for (int i = 0; i != 20; ++i) processTick();
        CHECK(arrayCalls == 1);
    }

    // --- debug log follows each query by id -------------------------------
    {
        // Only read what this block appends; the file may hold older runs.
        std::streamoff logStart = 0;
        {
            std::ifstream before("mysql_log.txt", std::ios::ate);
            if (before) logStart = before.tellg();
        }
        Call("mysql_log", { 1 | 2 | 4, 1 }); // LOG_ALL, text log
        int traceCalls = 0;
        Public("OnTrace", [&](const vector<cell> &) { ++traceCalls; });
        CHECK(Call("mysql_tquery", { h, Str("SELECT 'trace tquery'"), Str("OnTrace"), Str("") }) == 1);
        CHECK(Call("mysql_pquery", { h, Str("SELECT 'trace pquery'"), Str("OnTrace"), Str("") }) == 1);
        CHECK(TickUntil([&] { return traceCalls == 2; }));
        Call("mysql_log", { 1 | 2, 1 });

        std::ifstream file("mysql_log.txt");
        file.seekg(logStart);
        vector<string> lines;
        for (string line; std::getline(file, line);)
            lines.push_back(line);
        // The tag of the query whose queued line contains `text`, then every
        // stage must appear with that tag on the expected connection.
        auto CheckTrace = [&](const string &text, const string &worker) {
            string tag;
            for (const string &line : lines)
                if (line.find("queued on") != string::npos && line.find(text) != string::npos)
                {
                    const size_t at = line.find("q#");
                    tag = line.substr(at, line.find(' ', at) - at);
                }
            CHECK(!tag.empty());
            if (tag.empty()) return;
            auto Has = [&](const string &a, const string &b) {
                for (const string &line : lines)
                    if ((line.find(tag + " ") != string::npos || line.find(tag + "]") != string::npos)
                        && line.find(a) != string::npos && line.find(b) != string::npos)
                        return true;
                return false;
            };
            CHECK(Has("started after", "[" + worker));
            CHECK(Has("finished in", "[" + worker));
            CHECK(Has("calling \"OnTrace\"", "ProcessCallbacks"));
            CHECK(Has("callback took", "since queued"));
            CHECK(Has("[OnTrace, " + tag + "]", "executed within"));
        };
        CheckTrace("trace tquery", std::to_string(h) + "/tquery]");
        CheckTrace("trace pquery", std::to_string(h) + "/pool#");
    }

    // --- prepared statements ----------------------------------------------
    int stmtCalls = 0;
    Public("OnStmt", [&](const vector<cell> &) {
        ++stmtCalls;
        CHECK(Call("cache_get_row_count", { h }) == 1);
        const cell dest = Alloc(64);
        Call("cache_get_row", { 0, 0, dest, h, 64 });
        CHECK(ReadStr(dest) == "O'Brien");
        CHECK(Call("cache_get_field_type", { 0 }) == 253); // MYSQL_TYPE_VAR_STRING
        const cell isNull = Ref(-5);
        CHECK(Call("cache_is_value_index_null", { 0, 0, isNull }) == 1 && *Phys(isNull) == 0);
    });
    const cell stmt = Call("mysql_stmt_prepare", { h, Str("SELECT name FROM it_test WHERE id = ? AND name = ?") });
    CHECK(stmt > 0);
    CHECK(Call("mysql_stmt_bind_int", { stmt, 0, 1 }) == 1);
    CHECK(Call("mysql_stmt_bind_string", { stmt, 1, Str("O'Brien") }) == 1);
    CHECK(Call("mysql_stmt_execute", { stmt, Str("OnStmt"), Str("") }) == 1);
    CHECK(TickUntil([&] { return stmtCalls == 1; }));
    Call("mysql_stmt_close", { stmt });

    // --- transactions: commit and rollback ---------------------------------
    int txCalls = 0;
    Public("OnTx", [&](const vector<cell> &) { ++txCalls; });
    cell tx = Call("mysql_transaction_begin", { h });
    CHECK(tx > 0);
    Call("mysql_transaction_query", { tx, Str("INSERT INTO it_test (name, score) VALUES ('tx', 1)") });
    Call("mysql_transaction_query", { tx, Str("INSERT INTO it_test (name, score) VALUES ('tx', 2)") });
    CHECK(Call("mysql_transaction_commit", { tx, Str("OnTx"), Str("") }) == 1);
    CHECK(TickUntil([&] { return txCalls == 1; }));

    tx = Call("mysql_transaction_begin", { h });
    Call("mysql_transaction_query", { tx, Str("INSERT INTO it_test (name, score) VALUES ('rolled back', 0)") });
    Call("mysql_transaction_rollback", { tx });

    auto Count = [&]() {
        const cell cache = Call("mysql_query", { h, Str("SELECT COUNT(*) FROM it_test"), 1 });
        const cell n = Call("cache_get_row_int", { 0, 0, h });
        Call("cache_delete", { cache, h });
        return n;
    };
    CHECK(Count() == 1 + 20 + 2);

    // --- reconnect keeps the handle usable --------------------------------
    CHECK(Call("mysql_reconnect", { h }) == 1);
    int afterReconnect = 0;
    Public("OnAfterReconnect", [&](const vector<cell> &) { ++afterReconnect; });
    Call("mysql_tquery", { h, Str("SELECT 1"), Str("OnAfterReconnect"), Str("") });
    CHECK(TickUntil([&] { return afterReconnect == 1; }));

    // --- no query or callback is dropped under load ------------------------
    // More queries than the old query queue (16876) and more results than the
    // old callback queue (32648) could hold, all before a single ProcessTick.
    const int burst = 35000;
    int burstCalls = 0;
    Public("OnBurst", [&](const vector<cell> &) { ++burstCalls; });
    const cell burstQuery = Str("DO 0"), burstName = Str("OnBurst"), noFormat = Str("");
    for (int i = 0; i != burst; ++i)
        REQUIRE(Call("mysql_tquery", { h, burstQuery, burstName, noFormat }) == 1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (Call("mysql_unprocessed_queries", { h }) != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(Call("mysql_unprocessed_queries", { h }) == 0);
    processTick();
    CHECK(burstCalls == burst);

    // --- cleanup -------------------------------------------------------------
    Call("mysql_query", { h, Str("DROP TABLE it_test"), 0 });
    CHECK(Call("mysql_close", { h }) == 1);
    amxUnload(&amx);
    unload();
    dlclose(plugin);

    if (failures)
    {
        std::fprintf(stderr, "MySQL integration: %d check(s) failed\n", failures);
        return 1;
    }
    std::puts("MySQL integration passed: unreachable server, connect, format, tquery/pquery, pool queue, pquery fallback, query trace, cache, R41 getters/NULL/field types, errors, multiple results, callback arrays, stmt, transactions, reconnect, callback burst");
    return 0;
}
