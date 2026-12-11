// netlink_app.cpp - libNetLink.so: "Internet" screen in iDrive (ConnectedDrive, after "Vehicle Apps") for NBT Evo.
//
// Shows whether the head unit has internet (stack / interface, DNS, latency), where the car is (GPS or IP), the
// current weather there, and the head unit's own Wi-Fi (uap0 AP) name and password when the daemon finds them. The netlink-qnx daemon next to this library does the network work and writes the ready
// screen text to /dev/shmem/netlink/screen.txt. Opening the screen starts the daemon if it is not running (detached,
// own process group, keeps running when the screen is left); a posted Runnable re-reads the text once a second.
// "Check now" asks the daemon for a check by creating /dev/shmem/netlink/refresh.
//
// ids shared with NetLink.xml:
//   raDataModel 81..91  the lines of screen.txt: internet, local IP, public IP, DNS, location, coordinates, weather,
//                 wind, car Wi-Fi name, its password, status
//   hmiState 800  summary: internet and status lines, buttons Check now (raAction 51), Network (hmiAction 54 -> 820),
//                 Location and weather (hmiAction 55 -> 830), About (hmiAction 53 -> 810)
//   hmiState 820  network: local IP, public IP, DNS, car Wi-Fi name and password
//   hmiState 830  location, coordinates, weather, wind
//   hmiState 810  about text (static labels), version (raDataModel 80)
//   hmiState 840  Setup (hmiAction 56): the four internet paths; each button is a combinedAction whose raAction
//                 (701 / 704 / 707 / 710) writes "path <key>" to /dev/shmem/netlink/setup-request and opens 850
//   hmiState 920  Choose the hotspot (button 865 on 850, hmiAction 937): the ESP32's scan as buttons 921..926
//                 (raAction 931..936, labels 941..946, note 947); a pick opens 900 (focusEvent 65); Type the name
//                 (hmiAction 718) opens the speller
//   hmiState 870 / 900  Hotspot name / password (Type the name on 920, hmiAction 718): the HMI's own speller
//                 in an <input>; OK sends the whole text to the resultAction (717 / 741, nl_speller_text); after the
//                 name the app opens 900 (focusEvent 65), after the password it sends "hotspot" to the daemon and
//                 opens 850
//   hmiState 850  the chosen path as a wizard, from the daemon's setup.txt: the current step's heading (model 750),
//                 what to do now (727, 728) and only the button that step needs: Change the coding (raAction 712,
//                 the user's yes for the coding write), Enter hotspot name (718) or Try again (745). Always: All
//                 steps (hmiAction 715 -> 860, the step rows), Start over (713); Undo the coding
//                 change (714) only when a coding backup exists
// Log: /dev/shmem/netlink-app.log
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"
#include "nbte_dev.hpp"
extern "C" {
#include "nl_setup.h"
}

#define NL_APP_VERSION "0.3.4"

namespace {

const unsigned kMainState = 800, kNetworkState = 820, kLocationState = 830, kPathsState = 840, kSetupState = 850,
               kStepsState = 860;
const unsigned kActCheck = 51;
const unsigned kActConfirm = 712, kActReset = 713, kActRestoreCoding = 714, kActRetry = 745;
// the buttons on 850 that come and go: the current step's one action, and Undo when there is a coding backup
const unsigned kCodingButton = 861, kHotspotButton = 865, kRetryButton = 866, kUndoButton = 864;
const unsigned kStepsButton = 862, kStartOverButton = 863;   // only while a path is chosen
// setup.txt (nl_setup_screen): lines 0..9 go to models 720..729, the heading to 750, then the button key and undo
const unsigned kSetupModel0 = 720, kSetupModelLines = 10, kHeadingModel = 750;
const unsigned kHeadingLine = 10, kButtonLine = 11, kUndoLine = 12, kSetupLineCount = 13;
struct PathButton { unsigned action; const char* key; };
const PathButton kPaths[] = {{701, "bt-phone"}, {704, "wifi"}, {707, "esp-usb"}, {710, "esp-bt"}};
const unsigned kLineModel0 = 81, kLineCount = 11, kVersionModel = 80;
const char* const kStateDir = "/dev/shmem/netlink";
const char* const kLogPath = "/dev/shmem/netlink-app.log";
const unsigned kOpenMainEvent = 60;              // <focusEvent> whose target is kMainState
const unsigned kOpenNetworkEvent = 61;           // <focusEvent> whose target is kNetworkState
const unsigned kOpenLocationEvent = 62;          // <focusEvent> whose target is kLocationState
const unsigned kOpenPathsEvent = 63, kOpenSetupEvent = 64, kOpenPasswordEvent = 65;
const unsigned kActNameLetter = 716, kActNameDone = 717, kActNameSuggest = 719;
// "Choose the hotspot" (hmiState 920, T39): the networks the ESP32 sees as buttons 921.. (labels raDataModel 941..,
// raAction 931..); picking one opens the password; "Type the name" (718) keeps the speller for anything else
const unsigned kPickState = 920, kPickButton0 = 921, kPickAction0 = 931, kPickModel0 = 941, kPickNoteModel = 947;
const unsigned kActPassLetter = 740, kActPassDone = 741, kActPassSuggest = 742;
const unsigned kPollMs = 1000;
const unsigned kIdlePollMs = 2000;               // screen not in use: only the review request is looked at
const unsigned kMaxPolls = 3600 * 4;             // keep refreshing for 4 hours after the screen was last focused
const unsigned kRestartPolls = 10;               // while in use, look for a dead daemon every 10th poll
unsigned g_restartPolls;

bmw::PluginApp* g_app;
bmw::PluginApp* g_live;
void* g_vtbl[2 + bmw::kVtblSlots];
char g_server[256];
char g_conf[256];
bool g_polling;
unsigned g_polls = kMaxPolls;                    // idle until the screen is focused
char g_shown[2048];
char g_setupShown[1024];
int g_chosenPath = NL_PATH_NONE;                 // the path last pressed on 840; NL_PATH_NONE since the HMI started

void alog(const char* fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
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

// "<first>\n...\n<last>\n": a screen with only its first row and its status row (the last one)
const char* firstAndLast(const char* first, const char* last) {
    static char text[200];
    int k = snprintf(text, 96, "%s", first);
    if (k > 95) k = 95;
    for (unsigned i = 0; i + 1 < kLineCount; i++) text[k++] = '\n';
    snprintf(text + k, sizeof text - (size_t)k, "%s\n", last);
    return text;
}

// push the lines to the models; skip when nothing changed (most reads are identical)
void showLines(bmw::PluginApp* app, const char* text) {
    if (!strcmp(text, g_shown)) return;
    snprintf(g_shown, sizeof g_shown, "%s", text);
    const char* p = text;
    for (unsigned i = 0; i < kLineCount; i++) {
        char line[128];
        size_t j = 0;
        while (*p && *p != '\n' && j + 1 < sizeof line) line[j++] = *p++;
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
        line[j] = 0;
        app->updateModel(kLineModel0 + i, j ? line : " ");
    }
}

bool findServer() {
    static const char* const dirs[] = {"/var/opt/hmi/data/ID5/Plugins/NetLink", "/opt/hmi/ID5/data/rw/Plugins/NetLink",
                                       "/opt/hmi/ID5/data/ro/Plugins/NetLink", "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/NetLink", 0};
    for (int i = 0; dirs[i]; i++) {
        snprintf(g_server, sizeof g_server, "%s/netlink-qnx", dirs[i]);
        if (access(g_server, F_OK) == 0) {
            snprintf(g_conf, sizeof g_conf, "%s/netlink.conf", dirs[i]);
            return true;
        }
    }
    g_server[0] = 0;
    return false;
}

int serverPid() {                                // pid of a live server, 0 if none
    char path[128], buf[32];
    statePath(path, sizeof path, "netlink.pid");
    if (readText(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    return pid > 0 && kill(pid, 0) == 0 ? pid : 0;
}

void showStatus(bmw::PluginApp* app) {
    char path[128], text[2048];
    if (!g_server[0] && !findServer()) { showLines(app, firstAndLast("netlink-qnx missing", "Reinstall the NetLink app")); return; }
    statePath(path, sizeof path, "screen.txt");
    int n = readText(path, text, sizeof text);
    if (!serverPid()) {
        // keep the last result lines, replace the status line with the reason
        // (the last line is the status line; missing lines are padded)
        char out[2100];
        unsigned lines = 0;
        int i = 0, k;
        if (n > 0)
            for (; text[i] && lines < kLineCount - 1; i++)
                if (text[i] == '\n') lines++;
        k = snprintf(out, sizeof out, "%.*s", i, n > 0 ? text : "");
        for (; lines < kLineCount - 1 && k < (int)sizeof out - 2; lines++) out[k++] = '\n';
        snprintf(out + k, sizeof out - (size_t)k, "Stopped - press Check now\n");
        showLines(app, out);
        return;
    }
    showLines(app, n > 0 ? text : firstAndLast("Internet: checking...", "Starting..."));
}

void setVisible(bmw::PluginApp* app, unsigned component, bool visible) {
    bmw::Parcel p(visible);
    app->setProperty(component, bmw::kPropVisible, p);
}

// 850's buttons: the one of `key` ("coding", "hotspot", "retry", "" = none) and Undo
void showStepButtons(bmw::PluginApp* app, const char* key, bool undo) {
    setVisible(app, kCodingButton, !strcmp(key, "coding"));
    setVisible(app, kHotspotButton, !strcmp(key, "hotspot"));
    setVisible(app, kRetryButton, !strcmp(key, "retry"));
    setVisible(app, kUndoButton, undo);
}

// the path whose title the daemon wrote as the first line of setup.txt, NL_PATH_NONE for another first line
int pathOfTitle(const char* text) {
    size_t n = 0;
    while (text[n] && text[n] != '\n') n++;
    for (int path = NL_PATH_NONE + 1; path < NL_PATH_COUNT; path++) {
        const char* title = nl_path_title(path);
        if (strlen(title) == n && !strncmp(text, title, n)) return path;
    }
    return NL_PATH_NONE;
}

// the Setup screen: setup.txt as the daemon wrote it, one model per line, and the current step's button
void showSetup(bmw::PluginApp* app) {
    char path[128], text[1024];
    statePath(path, sizeof path, "setup.txt");
    if (readText(path, text, sizeof text) <= 0)
        snprintf(text, sizeof text, "Setup\n\n\n\n\n\n\nStarting...\n\n%s\nSetup\n\n\n",
                 serverPid() ? "" : "NetLink is not running");
    if (!strcmp(text, g_setupShown)) return;
    int shown = pathOfTitle(text);
    /* setup.txt of the previous path, until the daemon has read the request: keep the screen onPath cleared */
    if (shown != NL_PATH_NONE && g_chosenPath != NL_PATH_NONE && shown != g_chosenPath) return;
    snprintf(g_setupShown, sizeof g_setupShown, "%s", text);
    char lines[kSetupLineCount][128];
    const char* p = text;
    for (unsigned i = 0; i < kSetupLineCount; i++) {
        size_t j = 0;
        while (*p && *p != '\n' && j + 1 < sizeof lines[i]) lines[i][j++] = *p++;
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
        lines[i][j] = 0;
    }
    for (unsigned i = 0; i < kSetupModelLines; i++) app->updateModel(kSetupModel0 + i, lines[i][0] ? lines[i] : " ");
    app->updateModel(kHeadingModel, lines[kHeadingLine][0] ? lines[kHeadingLine] : " ");
    showStepButtons(app, lines[kButtonLine], !strcmp(lines[kUndoLine], "undo"));
    setVisible(app, kStepsButton, shown != NL_PATH_NONE);
    setVisible(app, kStartOverButton, shown != NL_PATH_NONE);
}

// the hotspot list: the ESP32's last scan reply (esp-scan, written by the pump), one button per network
char g_networks[NL_SCAN_MAX][NL_SSID_BYTES];
int g_networkCount = -1;                         // -1: not shown yet
char g_scanShown[400];
void showNetworks(bmw::PluginApp* app) {
    char path[128], text[400];
    statePath(path, sizeof path, "esp-scan");
    if (readText(path, text, sizeof text) <= 0) text[0] = 0;
    if (g_networkCount >= 0 && !strcmp(text, g_scanShown)) return;
    snprintf(g_scanShown, sizeof g_scanShown, "%s", text);
    g_networkCount = nl_scan_names(text, g_networks, NL_SCAN_MAX);
    for (int i = 0; i < NL_SCAN_MAX; i++) {
        if (i < g_networkCount) app->updateModel(kPickModel0 + i, g_networks[i]);
        setVisible(app, kPickButton0 + i, i < g_networkCount);
    }
    bool esp = pathOfTitle(g_setupShown) == NL_PATH_ESP_USB;  // only the ESP32 scans; Wi-Fi: type the name
    app->updateModel(kPickNoteModel, g_networkCount > 0 ? "Turn on the iPhone hotspot, pick it:"
                                     : !esp ? "Type the hotspot name below"
                                     : text[0] ? "No networks seen - hotspot on?" : "Looking for networks...");
}

// ---- polling (bmw::Runnable stand-in: vtable D1, D0, run) ------------------------------------------------------
struct PollRunnable { void** vptr; };
PollRunnable g_poll;
void* g_pollVtbl[5];
void runnableNoop(void*) {}

/* Screen reviews in the emulator (nbte_dev.hpp): the state files "open", "open-network" and
   "open-location" show the screen they name. */
void openOnRequest(bmw::PluginApp* app, const char* request, unsigned event) {
    char path[128];
    statePath(path, sizeof path, request);
    if (!nbte::requested(path)) return;
    alog("%s: focusEvent %u", request, event);
    app->triggerEvent(event);
}

void ensureServer();

void pollRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app) { g_polling = false; return; }
    openOnRequest(app, "open", kOpenMainEvent);
    openOnRequest(app, "open-network", kOpenNetworkEvent);
    openOnRequest(app, "open-location", kOpenLocationEvent);
    openOnRequest(app, "open-paths", kOpenPathsEvent);
    openOnRequest(app, "open-setup", kOpenSetupEvent);
    bool inUse = g_polls < kMaxPolls;
    if (inUse) {
        if (++g_restartPolls >= kRestartPolls) { g_restartPolls = 0; ensureServer(); }   // the daemon died: back up
        showStatus(app);
        showSetup(app);
        showNetworks(app);
        ++g_polls;
    }
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), inUse ? kPollMs : kIdlePollMs);
}

void keepPolling(bmw::PluginApp* app) {
    if (g_polling) return;                       // one Runnable in flight at a time (it is a single static object)
    if (!g_pollVtbl[4]) {
        g_pollVtbl[2] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[3] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[4] = reinterpret_cast<void*>(&pollRun);
        g_poll.vptr = g_pollVtbl + 2;
    }
    g_polling = true;
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
}

void startPolling(bmw::PluginApp* app) {         // the screen is in use: refresh it once a second from now on
    g_polls = 0;
    keepPolling(app);
}

// Start the server directly (no shell; system() fails inside HmiMain3D): stdio on /dev/null, own process group,
// default signal dispositions and an empty mask, so it outlives the screen and ignores HMI's signal setup.
int spawnServer(const char* cmd) {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) { alog("open /dev/null failed, errno %d", qm_errno); return -1; }
    int fdmap[3] = {nullfd, nullfd, nullfd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    char arg0[] = "netlink-qnx";
    char arg1[16];
    char arg2[] = "--conf";
    snprintf(arg1, sizeof arg1, "%s", cmd);
    char* argv[] = {arg0, arg1, arg2, g_conf, 0};
    if (strcmp(cmd, "serve")) argv[2] = 0;       // stop / status take no config
    char env0[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    char env1[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib";
    char* envp[] = {env0, env1, 0};
    int pid = spawn(g_server, 3, fdmap, &inh, argv, envp);
    int err = qm_errno;
    close(nullfd);
    alog("spawn(%s %s) -> %d", g_server, cmd, pid);
    if (pid <= 0) alog("spawn errno %d", err);
    return pid;
}

void ensureServer() {
    if (!g_server[0] && !findServer()) return;
    if (serverPid()) return;
    mkdir(kStateDir, 0777);
    spawnServer("serve");
}

// ---- handlers -----------------------------------------------------------------------------------------------
bool onCheck(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    char path[128];
    statePath(path, sizeof path, "refresh");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);   // the daemon polls for it once a second
    if (fd >= 0) close(fd);
    g_shown[0] = 0;
    ensureServer();
    showStatus(g_live);
    startPolling(g_live);
    return true;
}
// one request to the daemon (it reads and removes the file within a second); 0600: a hotspot request has a password
void setupRequest(const char* text) {
    char path[128];
    statePath(path, sizeof path, "setup-request");
    mkdir(kStateDir, 0777);
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { write(fd, text, strlen(text)); close(fd); }
    alog("setup request: %.8s", text);                          // a hotspot request holds the password
    ensureServer();
    if (g_live) { g_setupShown[0] = 0; showSetup(g_live); startPolling(g_live); }
}

bool onPath(void* self, unsigned action) {
    (void)self;
    for (unsigned i = 0; i < sizeof kPaths / sizeof kPaths[0]; i++) {
        if (kPaths[i].action != action) continue;
        char text[32];
        snprintf(text, sizeof text, "path %s\n", kPaths[i].key);
        g_chosenPath = nl_path_parse(kPaths[i].key);
        if (g_live) {                                           // before 850 opens, not a second later
            showStepButtons(g_live, "", false);
            setVisible(g_live, kStepsButton, true);
            setVisible(g_live, kStartOverButton, true);
            for (unsigned line = 1; line < kSetupModelLines; line++) g_live->updateModel(kSetupModel0 + line, " ");
            g_live->updateModel(kHeadingModel, "Checking...");
        }
        setupRequest(text);
    }
    return true;
}
bool onPathBtPhone(void* self, const bmw::Parcel&) { return onPath(self, kPaths[0].action); }
bool onPathWifi(void* self, const bmw::Parcel&) { return onPath(self, kPaths[1].action); }
bool onPathEspUsb(void* self, const bmw::Parcel&) { return onPath(self, kPaths[2].action); }
bool onPathEspBt(void* self, const bmw::Parcel&) { return onPath(self, kPaths[3].action); }
// hotspot entry: the speller keeps the text itself, only its OK result is read
char g_hotspotName[100];

bool spellerText(const char* what, const bmw::Parcel& p, char* out, int cap) {
    int n = nl_speller_text(p.getRawData(), p.size(), out, cap);
    alog("%s: %d bytes", what, n);                              // never the text: it may be the password
    return n >= 0;
}
bool onSpellerKey(void*, const bmw::Parcel&) { return true; }   // letters: the speller shows them, nothing to do
bool onNameDone(void*, const bmw::Parcel& p) {
    if (spellerText("hotspot name", p, g_hotspotName, sizeof g_hotspotName) && g_hotspotName[0] && g_live)
        g_live->triggerEvent(kOpenPasswordEvent);
    return true;
}
bool onPick(unsigned i) {
    if (!g_live || (int)i >= g_networkCount) return true;
    snprintf(g_hotspotName, sizeof g_hotspotName, "%s", g_networks[i]);
    alog("hotspot picked from the list: %u", i);
    g_live->triggerEvent(kOpenPasswordEvent);
    return true;
}
bool onPick0(void*, const bmw::Parcel&) { return onPick(0); }
bool onPick1(void*, const bmw::Parcel&) { return onPick(1); }
bool onPick2(void*, const bmw::Parcel&) { return onPick(2); }
bool onPick3(void*, const bmw::Parcel&) { return onPick(3); }
bool onPick4(void*, const bmw::Parcel&) { return onPick(4); }
bool onPick5(void*, const bmw::Parcel&) { return onPick(5); }
bool onPasswordDone(void*, const bmw::Parcel& p) {
    char psk[100], text[220];
    if (!spellerText("hotspot password", p, psk, sizeof psk)) return true;
    snprintf(text, sizeof text, "hotspot\n%s\n%s\n", g_hotspotName, psk);
    setupRequest(text);                                         // the daemon checks the lengths and says so on 850
    memset(psk, 0, sizeof psk);
    memset(text, 0, sizeof text);
    if (g_live) g_live->triggerEvent(kOpenSetupEvent);
    return true;
}

bool onConfirm(void*, const bmw::Parcel&) { setupRequest("confirm\n"); return true; }
bool onReset(void*, const bmw::Parcel&) { setupRequest("reset\n"); return true; }
bool onRetry(void*, const bmw::Parcel&) { setupRequest("retry\n"); return true; }
bool onRestoreCoding(void*, const bmw::Parcel&) { setupRequest("restore-coding\n"); return true; }

bool onScreenFocus(void*, const bmw::Parcel&) {
    if (g_live) {
        ensureServer();
        g_shown[0] = g_setupShown[0] = 0;
        showStatus(g_live);
        showSetup(g_live);
        g_networkCount = -1;
        showNetworks(g_live);
        startPolling(g_live);
    }
    return true;
}

void addAction(bmw::PluginApp* self, unsigned id, bool (*stub)(void*, const bmw::Parcel&)) {
    bmw::ActionDelegate d;
    d.object = self;
    d.stub = stub;
    self->addHandler(id, d);
}

bool appOnInit(bmw::PluginApp* self) {
    g_live = self;
    addAction(self, kActCheck, &onCheck);
    addAction(self, kPaths[0].action, &onPathBtPhone);
    addAction(self, kPaths[1].action, &onPathWifi);
    addAction(self, kPaths[2].action, &onPathEspUsb);
    addAction(self, kPaths[3].action, &onPathEspBt);
    addAction(self, kActConfirm, &onConfirm);
    addAction(self, kActNameLetter, &onSpellerKey);
    addAction(self, kActNameSuggest, &onSpellerKey);
    addAction(self, kActNameDone, &onNameDone);
    {
        bool (*const picks[NL_SCAN_MAX])(void*, const bmw::Parcel&) = {&onPick0, &onPick1, &onPick2, &onPick3,
                                                                       &onPick4, &onPick5};
        for (unsigned i = 0; i < NL_SCAN_MAX; i++) addAction(self, kPickAction0 + i, picks[i]);
    }
    addAction(self, kActPassLetter, &onSpellerKey);
    addAction(self, kActPassSuggest, &onSpellerKey);
    addAction(self, kActPassDone, &onPasswordDone);
    addAction(self, kActReset, &onReset);
    addAction(self, kActRetry, &onRetry);
    addAction(self, kActRestoreCoding, &onRestoreCoding);
    bmw::ActionDelegate f;
    f.object = self;
    f.stub = &onScreenFocus;
    self->addHandler(kMainState, bmw::kHandlerFocus, f);
    self->addHandler(kNetworkState, bmw::kHandlerFocus, f);
    self->addHandler(kLocationState, bmw::kHandlerFocus, f);
    self->addHandler(kPathsState, bmw::kHandlerFocus, f);
    self->addHandler(kSetupState, bmw::kHandlerFocus, f);
    self->addHandler(kStepsState, bmw::kHandlerFocus, f);
    self->addHandler(kPickState, bmw::kHandlerFocus, f);
    bool ok = self->onInit();
    /* start the daemon at HMI start, not only when the screen opens: other apps (Weather) use the internet
       capability it publishes in /dev/shmem/nbte/internet */
    ensureServer();
    self->updateModel(kVersionModel, "NetLink " NL_APP_VERSION " - plain HTTP");
    showLines(self, g_server[0] ? firstAndLast("Internet: not checked yet", "Open to start the check") : "netlink-qnx missing\n");
    keepPolling(self);
    alog("onInit -> %d, server %s", (int)ok, g_server[0] ? g_server : "(missing)");
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    alog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    alog("onFinalize");
    g_live = 0;
    self->onFinalize();
}

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    alog("create(%s) NetLink " NL_APP_VERSION, name ? name : "(null)");
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "NetLink"), 1, 0,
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
    void** vt = *reinterpret_cast<void***>(app);
    reinterpret_cast<void (*)(void*)>(vt[1])(app);   // deleting destructor
    if (app == g_app) g_app = 0;
}

} // namespace

// Lets the Apps list show this screen (nbte_apps.hpp).
NBTE_OPEN_SCREEN(g_live, kOpenMainEvent)

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "Internet", "bmwssh", 1, &createApp, &destroyApp
};
