// weather_app.cpp - libWeather.so: Open-Meteo weather in the ConnectedDrive tile pad (and a "Weather" row) of NBT Evo.
//
// The plugin does no networking: weatherd (next to this library) fetches Open-Meteo and writes
// /dev/shmem/weather/current.txt (key=value, see wx_core.h). The plugin starts weatherd once (detached, own process
// group), re-reads the file every 5 s for the whole HMI session (the pad is on the main menu, there is no focus event
// to hang the polling on) and pushes changed lines to the models. "Update now" creates /dev/shmem/weather/refresh.
//
// ids shared with Weather.xml:
//   hmiState 900  lines raDataModel 91..93 (temp + cond, detail or daemon status, place + updated), version 90
//   raAction 61   Update now
//   hmiState 905  "5-day forecast" (hmiAction 62 from a button of 900): raDataModel 102..106, one day per row
//   pad view 950 -> model 96 (raListModel, tile cells), textModel 97 (menu label), iconModel 98 (menu preview)
// Position: the SDK GPS publisher (nbte_gps_cds.hpp) listens to the HMI's own CDS broadcast navigation.GPSPosition
// (nothing is taken from the navigation) and keeps /dev/shmem/nbte/gps for weatherd and any other app; weatherd
// rounds it to 0.01 deg. Coordinates are never logged.
// Log: /dev/shmem/weather-app.log
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"
#include "nbte_dev.hpp"
#include "nbte_pad.hpp"
#include "nbte_gps_cds.hpp"
#include "wx_core.h"

#ifdef WX_DIAG
/* Diagnostic build (./build-diag.sh): no Parcel/setProperty imports (bisect against 0.1.x), and createApp probes
   dlopen() of candidate plugin files from inside HmiMain3D with the loader's own flags, logging dlerror(). */
#define WX_APP_VERSION "0.4.1-diag"
#else
#define WX_APP_VERSION "0.5.0"
#endif

namespace {

const unsigned kActUpdate = 61;
const unsigned kVersionModel = 90, kLine0 = 91, kPadModel = 96, kPicturePadModel = 99;
const unsigned kDayModel = 102;   // raDataModel 102..106: rows of the "5-day forecast" state 905 (day1..day5)
const char* const kStateDir = "/dev/shmem/weather";
const char* const kLogPath = "/dev/shmem/weather-app.log";
const unsigned kPollMs = 5000;

bmw::PluginApp* g_app;
bmw::PluginApp* g_live;
void* g_vtbl[2 + bmw::kVtblSlots];
char g_server[256];
char g_conf[256];
char g_shown[1024];
bool g_polling;
bool g_padsRegistered;

// Pad registration (HmiMain3D, static analysis): CAbstractPadView registers with CRhmiPadService only when the app
// sets property 1 (enabled) = true at runtime (setEnabled 0x11ae520 -> registerPadView 0x11adf30 -> createMenuEntry
// 0x11ada94), and createMenuEntry refuses a pad without a UUID, which comes from property 55 (setUuid 0x11acce4,
// standard 8-4-4-4-12 string). Done once, on the first poll tick, i.e. after the views were generated.
const unsigned kPropEnabled = 1, kPropUuid = 55;
struct PadDef { unsigned id; const char* uuid; unsigned focusEvent; };
const PadDef kPads[] = {
    {950, "6f1c2a10-5e7d-4b8a-9c3e-0a1b2c3d4e50", 960},   // "Weather": temperature, place, condition, small icon
    {951, "6f1c2a10-5e7d-4b8a-9c3e-0a1b2c3d4e51", 0},     // "Weather (picture)": the condition picture only
};

// A registered pad only becomes the tile content when (a) its UUID is the stored LUM pad of its padState
// (CRhmiPadService::checkAndRestoreLum 0x105ffbc; a fresh UUID logs "New pad ... -> No LUM"), (b) the user picks it
// in Settings > Contents of main menu, or (c) the app fires a pad focus event: <focusEvent target="<pad id>"/> with
// event params 56 = HMIEVENT_PARAM_PADFOCUSEVENT_OVERRIDEMASK (bit0 permanent, bit1 timeout, bit3 removeOnTouch) and
// 57 = timeout ms (>= 500) -> CFocusEvent::performInternal 0x10cc79c -> CAbstractPadView::performFocusEvent 0x11ad114,
// which needs app permission bit 21 (pad focus) and, for a permanent override of an occupied tile, bit 22.
// 0.2.2 tries (c) as a temporary override only (nothing persists): one pad per attempt, kFocusGapTicks apart, so a
// screenshot taken during an attempt names the pad layout that renders.
const int kPadFocusMask = 0x2, kPadFocusTimeoutMs = 20000;
const size_t kRowRoom = 32;                         // characters a row of the app's screen shows unclipped
const unsigned kOpenScreenEvent = 965;             // <focusEvent> whose target is the app's hmiState
const unsigned kParamOverrideMask = 56, kParamTimeout = 57;
const unsigned kFocusFirstTick = 2, kFocusGapTicks = 6;   // 10 s after registration, then every 30 s
unsigned g_tick;
bool g_cdsOn;
unsigned g_gpsSeen;

void alog(const char* fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    /* "t=<epoch> pid=<pid>" prefix: tells HMI start-up timing apart from "never loaded", and a dlcheck run from the HMI */
    int h = snprintf(line, sizeof line, "t=%ld pid=%d ", (long)time(0), getpid());
    if (h < 0 || h >= (int)sizeof line) h = 0;
    int n = vsnprintf(line + h, sizeof line - 1 - (size_t)h, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n += h;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    int fd = open(kLogPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

int readText(const char* path, char* buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

void statePath(char* dst, size_t n, const char* name) { snprintf(dst, n, "%s/%s", kStateDir, name); }

bool findServer() {
    static const char* const dirs[] = {"/var/opt/hmi/data/ID5/Plugins/Weather", "/opt/hmi/ID5/data/rw/Plugins/Weather",
                                       "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/Weather", 0};
    for (int i = 0; dirs[i]; i++) {
        snprintf(g_server, sizeof g_server, "%s/weatherd", dirs[i]);
        if (access(g_server, F_OK) == 0) {
            snprintf(g_conf, sizeof g_conf, "%s/weather.conf", dirs[i]);
            return true;
        }
    }
    g_server[0] = 0;
    return false;
}

int serverPid() {
    char path[128], buf[32];
    statePath(path, sizeof path, "weatherd.pid");
    if (readText(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    return pid > 0 && kill(pid, 0) == 0 ? pid : 0;
}

int spawnServer() {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) return -1;
    int fdmap[3] = {nullfd, nullfd, nullfd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    char arg0[] = "weatherd", arg1[] = "serve", arg2[] = "--conf";
    char* argv[] = {arg0, arg1, arg2, g_conf, 0};
    char env0[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    char env1[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib";
    char* envp[] = {env0, env1, 0};
    int pid = spawn(g_server, 3, fdmap, &inh, argv, envp);
    int err = qm_errno;
    close(nullfd);
    alog("spawn(%s serve) -> %d errno %d", g_server, pid, pid > 0 ? 0 : err);
    return pid;
}

void ensureServer() {
    if (!g_server[0] && !findServer()) return;
    if (serverPid()) return;
    mkdir(kStateDir, 0777);
    spawnServer();
}

// The pad's model must be a raListModel: CAbstractPadView::init casts it to CRemoteAppListModel. bmw::DataTableBase
// takes one Map per column, keyed by row (libCoreFramework rows() 0xaa78 / at() 0xab78); Weather.xml maps the columns
// to the pad widget params with modelType="CustomMapping" (docs/connecteddrive-weather.md sections 14-18).
// Cell syntax (weather.conf "pad_cells=" for model 96, "picture_pad_cells=" for model 99): one row, cells split by
// '|' in the column order of Weather.xml; nbte::PadRow (apps/sdk/nbte_pad.hpp) sends it. {key} = a current.txt
// value, plus {t} = temperature rounded to a whole number, {unit} = its unit and {tile_temp} = "min / max °C" when
// the daily range is known, else the current temperature.
// "{key:N}" cuts a long value to N characters with a full stop ("Ivano-Fr."): the text lines beside the big number
// hold about 12 characters ("°C " + 9) and clip without an ellipsis. A cell that is exactly "{cond}" is sent as a
// TextDB id, so the HMI shows the condition in its own language (Cyrillic works there, char strings are Latin-1
// only).
// "@icon" / "@titleicon" = ImageDB id of the condition picture / small icon (Variant type 0x2b), "@true" / "@false" =
// Boolean, "@preinst:<handle>" = theme resource handle (Variant type 87, PREINST_IMAGE_ID).
// Model 96 drives LT_Table_ID6L_Com_Pad_NoCall (the stock Communication tile: a big number, two text lines, an
// icon + text row at the bottom; nothing has a box): Date_TextDay, Date_TextMonth, Date_TextYear, Smartphone_Icon,
// Smartphone_Text, SmartphoneVisible, Smartphone_FirstPhoneVisible, Smartphone_IconVisible. The big number column
// is two digits wide, hence {t}. A key the widget does not have breaks the pad.
// Model 99 drives LT_Table_ID6L_Not_Pad (the stock Notifications tile): Notification_Icon = large centred picture,
// Notification_Text = big text drawn over that picture (kept blank), NoMessageVisible + NoMessage_Text = one
// centred text line under a stripline (about 20 characters).
const char* const kDefaultPadCells = "{t}|{unit} {place:9}|{tile_temp}|@icon|{cond}|@true|@true|@true";
const char* const kPicturePadCells = "@icon| |@true|{t} {unit}  {place:11}";
void fillPad(bmw::PluginApp* app, unsigned model, const char* spec, const char* current) {
    char cells[256], values[1280], range[32], temp[32], whole[16];
    snprintf(cells, sizeof cells, "%s", spec);
    snprintf(values, sizeof values, "%s", current);
    size_t vl = strlen(values);
    wx_kv_get(current, "temp", temp, sizeof temp);
    wx_whole_temp(whole, sizeof whole, temp);
    vl += snprintf(values + vl, sizeof values - vl, "\nt=%s\nunit=\xc2\xb0""C\n", whole);
    if (wx_kv_get(current, "range", range, sizeof range) && range[0])
        snprintf(values + vl, sizeof values - vl, "tile_temp=%s \xc2\xb0""C\n", range);
    else
        snprintf(values + vl, sizeof values - vl, "tile_temp=%s\n", temp);
    char cond[48];
    wx_kv_get(current, "cond", cond, sizeof cond);
    const int condId = wx_cond_text_id(cond);
    nbte::PadRow row;
    for (char* cell = cells; cell;) {
        char* end = cell;
        while (*end && *end != '|') end++;
        const bool last = !*end;
        *end = 0;
        if (!strcmp(cell, "@icon") || !strcmp(cell, "@titleicon")) {   /* ImageDB id of the condition picture */
            char icon[24];
            wx_kv_get(current, "icon", icon, sizeof icon);
            row.image((cell[1] == 't' ? WX_TITLE_ICON_BASE : WX_ICON_BASE) + (unsigned)wx_icon_index(icon));
        } else if (!strncmp(cell, "@preinst:", 9)) {   /* theme resource handle, e.g. @preinst:1342179341 */
            row.themeImage((unsigned)strtol(cell + 9, 0, 0));
        } else if (!strcmp(cell, "@true") || !strcmp(cell, "@false")) {   /* Boolean columns (visibility flags) */
            row.flag(cell[1] == 't');
        } else if (!strcmp(cell, "{cond}") && condId) {   /* a cell of its own: shown in the HMI language */
            row.textId((unsigned)condId);
        } else {
            char value[128];
            wx_expand(cell, values, value, sizeof value);
            wx_utf8_to_latin1(value);
            row.text(value);
        }
        cell = last ? 0 : end + 1;
    }
    alog("pad model %u: %u cells", model, row.count());
    row.show(app, model);
}

void showPad(bmw::PluginApp* app, const char* current) {
    char conf[2048], cells[256];
    if (readText(g_conf, conf, sizeof conf) <= 0 || !wx_kv_get(conf, "pad_cells", cells, sizeof cells) || !cells[0])
        snprintf(cells, sizeof cells, "%s", kDefaultPadCells);
    fillPad(app, kPadModel, cells, current);
    if (readText(g_conf, conf, sizeof conf) <= 0 || !wx_kv_get(conf, "picture_pad_cells", cells, sizeof cells) ||
        !cells[0])
        snprintf(cells, sizeof cells, "%s", kPicturePadCells);
    fillPad(app, kPicturePadModel, cells, current);
}

// The forecast rows come ready-made from weatherd (current.txt day1..day5, see wx_core.h wx_fmt_day).
void showDays(bmw::PluginApp* app, const char* text) {
    char key[8], line[64];
    for (unsigned i = 0; i < WX_DAYS; i++) {
        snprintf(key, sizeof key, "day%u", i + 1);
        if (!wx_kv_get(text, key, line, sizeof line)) snprintf(line, sizeof line, "%s", i ? " " : "No forecast yet");
        app->updateModel(kDayModel + i, line);
    }
}

void show(bmw::PluginApp* app) {
    char path[128], text[1024];
    statePath(path, sizeof path, "current.txt");
    if (readText(path, text, sizeof text) <= 0)
        snprintf(text, sizeof text, "temp=--\ncond=%s\n", g_server[0] ? "Waiting for weather data" : "weatherd missing");
    /* the daemon status is part of the cache key: the first show() can run before weatherd writes its pid file,
       and current.txt may not change for 10 min after that */
    const bool running = serverPid() != 0;
    size_t tl = strlen(text);
    snprintf(text + tl, sizeof text - tl, "\nrunning=%d", running ? 1 : 0);
    if (!strcmp(text, g_shown)) return;
    snprintf(g_shown, sizeof g_shown, "%s", text);
    char temp[32], cond[48], detail[64], place[48], updated[16], line[128];
    wx_kv_get(text, "temp", temp, sizeof temp);
    wx_kv_get(text, "cond", cond, sizeof cond);
    wx_kv_get(text, "detail", detail, sizeof detail);
    wx_kv_get(text, "place", place, sizeof place);
    wx_kv_get(text, "updated", updated, sizeof updated);
    snprintf(line, sizeof line, "%s  %s", temp, cond);
    app->updateModel(kLine0, line);
    /* no status row (the buttons sit right under the summary): a stopped daemon replaces the detail line */
    app->updateModel(kLine0 + 1, !running ? "weatherd not running" : detail[0] ? detail : " ");
    /* place + time share one row: the state shows 6 rows and labels cannot take focus to scroll */
    /* a row clips after about kRowRoom characters; the data source is named on the version row */
    snprintf(line, sizeof line, "%s%s%s%s", place, place[0] && updated[0] ? " - " : "", updated[0] ? "updated " : "",
             updated);
    if (strlen(line) > kRowRoom && place[0] && updated[0]) snprintf(line, sizeof line, "%s, %s", place, updated);
    app->updateModel(kLine0 + 2, line[0] ? line : " ");
    showDays(app, text);
    showPad(app, text);
}

// ---- position from CDS: the SDK publisher (nbte_gps_cds.hpp) keeps /dev/shmem/nbte/gps for weatherd and any app ---
void cdsSubscribe(bmw::PluginApp* app) {
    if (g_cdsOn) return;
    nbte::gps::subscribe(app);
    g_cdsOn = true;
    alog("CDS: GPS publisher on (navigation.GPSPosition + GPSExtendedInfo -> " NBTE_GPS_PATH ")");
}

void cdsUnsubscribe(bmw::PluginApp* app) {
    if (!g_cdsOn) return;
    nbte::gps::unsubscribe(app);
    g_cdsOn = false;
}

// One log line when the first CDS position arrives (usable or not); the position itself is never logged.
void gpsReport() {
    nbte::gps::refresh();
    const nbte::gps::State& s = nbte::gps::state();
    if (g_gpsSeen || !s.positions) return;
    g_gpsSeen = 1;
    alog("CDS navigation.GPSPosition: %s", s.fixes ? "usable" : "no position");
}

// ---- polling (bmw::Runnable stand-in: vtable D1, D0, run) ------------------------------------------------------
struct PollRunnable { void** vptr; };
PollRunnable g_poll;
void* g_pollVtbl[5];
void runnableNoop(void*) {}

void registerPads(bmw::PluginApp* app) {
    if (g_padsRegistered) return;
    g_padsRegistered = true;
#ifdef WX_DIAG
    alog("pads: skipped (diag build, no setProperty)");
    (void)app;
#else
    for (const PadDef& p : kPads) {
        /* one log line before each call: if the HMI dies inside setProperty the last line names the step */
        alog("pad %u: setProperty(55 uuid %s)", p.id, p.uuid);
        {
            bmw::BasicString<char> uuid(p.uuid);
            app->setProperty(p.id, kPropUuid, bmw::Parcel(uuid));
        }
        alog("pad %u: setProperty(1 enabled=true)", p.id);
        app->setProperty(p.id, kPropEnabled, bmw::Parcel(true));
        alog("pad %u: done", p.id);
    }
#endif
}

void setInt(bmw::Map<unsigned, bmw::Variant>& m, unsigned key, int value) {
    bmw::Variant& v = m[key];
    if (v.m_obj) delete v.m_obj;
    v.m_obj = new bmw::Variant::ObjectContainer<int>(value);
}

void padFocusAttempts(bmw::PluginApp* app) {
#ifdef WX_DIAG
    (void)app;
#else
    if (g_tick < kFocusFirstTick || (g_tick - kFocusFirstTick) % kFocusGapTicks) return;
    unsigned i = (g_tick - kFocusFirstTick) / kFocusGapTicks;
    if (i >= sizeof kPads / sizeof kPads[0]) return;
    const PadDef& p = kPads[i];
    if (!p.focusEvent) return;
    alog("pad %u: focusEvent %u {56: mask 0x%x, 57: %d ms} ...", p.id, p.focusEvent, kPadFocusMask, kPadFocusTimeoutMs);
    {
        bmw::Map<unsigned, bmw::Variant> params;
        setInt(params, kParamOverrideMask, kPadFocusMask);
        setInt(params, kParamTimeout, kPadFocusTimeoutMs);
        app->triggerEventWithMap(p.focusEvent, params);
    }
    alog("pad %u: focusEvent %u returned (look at the CD tile now, %d s)", p.id, p.focusEvent, kPadFocusTimeoutMs / 1000);
#endif
}

/* Screen reviews in the emulator (nbte_dev.hpp): the state file "open" shows the app's screen. */
void openOnRequest(bmw::PluginApp* app) {
    char path[128];
    statePath(path, sizeof path, "open");
    if (!nbte::requested(path)) return;
    alog("open: focusEvent %u", kOpenScreenEvent);
    app->triggerEvent(kOpenScreenEvent);
}

void pollRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app) { g_polling = false; return; }
    registerPads(app);
#ifndef WX_DIAG
    gpsReport();
    if (g_tick == 1) cdsSubscribe(app);          // ~10 s after onInit (CDS wants the plugin settled first)
#endif
    padFocusAttempts(app);
    openOnRequest(app);
    ++g_tick;
    show(app);
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
}

void startPolling(bmw::PluginApp* app) {
    if (g_polling) return;
    g_pollVtbl[2] = reinterpret_cast<void*>(&runnableNoop);
    g_pollVtbl[3] = reinterpret_cast<void*>(&runnableNoop);
    g_pollVtbl[4] = reinterpret_cast<void*>(&pollRun);
    g_poll.vptr = g_pollVtbl + 2;
    g_polling = true;
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
}

bool onUpdate(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    char path[128];
    statePath(path, sizeof path, "refresh");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) close(fd);
    ensureServer();
    g_shown[0] = 0;
    show(g_live);
    return true;
}

bool appOnInit(bmw::PluginApp* self) {
    g_live = self;
    bmw::ActionDelegate d;
    d.object = self;
    d.stub = &onUpdate;
    self->addHandler(kActUpdate, d);
    bool ok = self->onInit();
    findServer();
    self->updateModel(kVersionModel, "Weather " WX_APP_VERSION " - open-meteo.com");
    ensureServer();
    show(self);
    startPolling(self);
    alog("onInit -> %d, server %s", (int)ok, g_server[0] ? g_server : "(missing)");
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    alog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    alog("onFinalize");
#ifndef WX_DIAG
    cdsUnsubscribe(self);
#endif
    g_live = 0;
    g_padsRegistered = false;
    g_tick = 0;
    self->onFinalize();
}

#ifdef WX_DIAG
extern "C" void* dlopen(const char* path, int mode);
extern "C" char* dlerror(void);
/* bmw::DynamicLibrary::load (libCoreFramework 0x13318) = dlopen(path, 0x202); repeat it in-process for each probe
   file (copies of 0.2.0 / 0.2.1 with the soname patched, so ldqnx cannot hand back this library's own handle). */
void diagProbe() {
    static const char* const kSyms[] = {"_ZN3bmw6ParcelC1Eb", "_ZN3bmw6ParcelC1ERKNS_11BasicStringIcEE",
                                        "_ZN3bmw6ParcelD1Ev", "_ZN3bmw9PluginApp11setPropertyEjjRKNS_6ParcelE"};
    for (const char* name : kSyms) {
        void* a = dlsym(QM_RTLD_DEFAULT, name);
        alog("diag: dlsym(DEFAULT, %s) = %p%s%s", name, a, a ? "" : " ", a ? "" : dlerror());
    }
    static const char* const kFiles[] = {"/var/opt/hmi/data/ID5/Plugins/Weather/probe-020",
                                         "/var/opt/hmi/data/ID5/Plugins/Weather/probe-021"};
    for (const char* f : kFiles) {
        alog("diag: dlopen(%s, 0x202) ...", f);
        void* h = dlopen(f, 0x202);
        if (!h) { const char* e = dlerror(); alog("diag: dlopen FAILED: %s", e ? e : "(no dlerror)"); continue; }
        alog("diag: dlopen OK handle=%p pluginAppInfo=%p", h, dlsym(h, "pluginAppInfo"));
    }
}
#endif

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    alog("create(%s) Weather " WX_APP_VERSION, name ? name : "(null)");
#ifdef WX_DIAG
    diagProbe();
#endif
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "Weather"), 1, 0,
                                                   bmw::RHMI_INTERFACE_VERSION_1, params, config);
    void** base = *reinterpret_cast<void***>(app);
    memcpy(g_vtbl, base - 2, sizeof g_vtbl);
    g_vtbl[2 + bmw::kSlotOnInit] = reinterpret_cast<void*>(&appOnInit);
    g_vtbl[2 + bmw::kSlotOnError] = reinterpret_cast<void*>(&appOnError);
    g_vtbl[2 + bmw::kSlotOnFinalize] = reinterpret_cast<void*>(&appOnFinalize);
    *reinterpret_cast<void***>(app) = g_vtbl + 2;
    g_app = app;
    return app;
}

void destroyApp(void* app) {
    alog("destroy(%p)", app);
    if (!app) return;
    g_live = 0;
    g_padsRegistered = false;
    void** vt = *reinterpret_cast<void***>(app);
    reinterpret_cast<void (*)(void*)>(vt[1])(app);
    if (app == g_app) g_app = 0;
}

} // namespace

// lld sets DT_INIT to a defined `_init`; ldqnx.so.2 runs it right after mapping/relocating the library. It only logs:
// "dlopen" without a following "create(" means the HMI loaded the file but did not call createApp.
extern "C" __attribute__((visibility("hidden"))) void _init(void) { alog("dlopen Weather " WX_APP_VERSION); }

// Lets the Apps list show this screen (nbte_apps.hpp).
NBTE_OPEN_SCREEN(g_live, kOpenScreenEvent)

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "Weather", "bmwssh", 1, &createApp, &destroyApp
};
