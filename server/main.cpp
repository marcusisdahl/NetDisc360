// SPDX-License-Identifier: MIT
// NetDisc360, a NetISO server for Aurora: one program in place of
// netiso-srv. It serves the games in folders (and their subfolders) to the
// NetISO plugin, noticing new ones without a restart, and keeps the console's
// Hdd1:\NetDisc360\Games game folders in step with them over Aurora's FTP server, with
// NetISO Sync's own code (shared/library.cpp). The launcher XEXs it writes are
// built into it. Its dashboard is a web page it serves itself (web.cpp), where
// the settings can be changed while it runs.
//
//   netdisc [options] [game folder ...]      (netdisc -h lists them)
#include "../shared/helper.h"
#include "../shared/library.h"
#include "app.h"
#include "aurora.h"
#include "auroradb.h"
#include "backup.h"
#include "compress.h"
#include "tasks.h"
#include "config.h"
#include "console_identity.h"
#include "discmap.h"
#include "discs.h"
#include "health.h"
#include "ftp.h"
#include "guests.h"
#include "picture.h"
#include "saves.h"
#include "stats.h"
#include "sync.h"
#include "installed.h"
#include "party.h"
#include "relay.h"
#include "system.h"
#include "systemlink.h"
#include "titleupdates.h"
#include "update.h"
#include "users.h"
#include "version.h"
#include "../shared/build_id.h"
#include "wake.h"
#include "web.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <random>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <time.h>
#include <vector>
#include "resource.h"
#ifdef _WIN32
#include <iphlpapi.h>
#include <mstcpip.h>
#pragma comment(lib, "iphlpapi.lib")
typedef int AddressLength;
#else
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <signal.h>
typedef socklen_t AddressLength;
#endif

using namespace nia;

namespace {
// PartyWait, PartySpinAsk and PartySignIn are NetDiscParty.xex's (party/),
// not NetISO's: see Connection::PartyRequest.
enum { Ping = 0, GetIsoSize = 1, HasType1File = 2, ReadData = 3, GetIsoName = 4, MountIso = 5, PartyWait = 0x5057, PartySpinAsk = 0x5053, PartySignIn = 0x5049, PartyEditAsk = 0x5045, PartyJobAsk = 0x504A, Header = 20,
       MaxReadBytes = 16 << 20, MaxNameBytes = 4096, MaxDepth = 8, RateSeconds = 120, WebPort = 8360 };
// An ISO counts as settled, and gets pushed, when nothing about it changed for this long.
const double SettleSeconds = 10, ProbeDownSeconds = 15, RetrySkippedSeconds = 600, RetryFailedSeconds = 60, ScanRetrySeconds = 30;
// A console that connected once (no --xbox) but not for this long is probed only every IdleProbeSeconds.
const double IdleSeconds = 86400, IdleProbeSeconds = 600;
// While a console is in a game, its FTP port is tried this long after the
// mount and then this often, to see when it's back in Aurora (AuroraLoop).
const double FirstProbeSeconds = 5, GameProbeSeconds = 15;
// Read after it got back to Aurora: a game started from the disc again.
const U64 RelaunchBytes = 32ull << 20;
// Read after a mount: the game was played (see PlayStarted).
const U64 PlayBytes = 16ull << 20;
// A console that answered pings before is offline after this many unanswered
// in a row, each waited for this long, and once its NetISO connections end
// (PingLoop), which a quick keepalive makes them do within SuspectSeconds.
const int OfflinePings = 3, PingTimeoutMs = 3000;
const double SuspectSeconds = 20;
const int ScanTries = 20;
const size_t LogKeep = 3000, EventKeep = 100;

// Where NetDisc360 keeps its files on a console (see shared/helper.h): the
// game folders in the Xbox folder (Options::xboxFolder, DefaultXboxFolder
// unless set), which Aurora scans on its own, and NetDisc360's own files (the
// helper, wake.ini, the filter's markers) in XboxAppFolder. Both were in
// OldXboxFolder before; MoveOldFolder moves a console's tiles from there.
const char DefaultXboxFolder[]="/Hdd1/NetDisc360/Games", OldXboxFolder[]="/Hdd1/NetISO", HddAppFolder[]="/Hdd1/Apps/NetDisc360";

struct Options {
    std::vector<std::string> folders;
    std::string ftpUser, ftpPassword, xboxFolder, aurora, launcherPath, bootPath;
    std::string pluginPath;  // --plugin: the NetDisc360.xex the Health page puts on consoles, instead of the one built in.
    std::string configPath;  // The settings file (UTF-8), if there is one.
    std::string webAddress;  // Where the dashboard listens: 127.0.0.1 (this PC) or 0.0.0.0.
    int port, ftpPort, webPort;
    std::vector<DWORD> xboxes;  // --xbox: the consoles to update; none: every console that connects.
    bool push, filter, scan, verbose, pushOnce;
    bool webLan;      // The dashboard's "other devices" switch: listens on 0.0.0.0 instead of webAddress.
    bool setupDone;   // The dashboard's setup steps were done once.
    bool wizardDone;  // The first start's setup wizard was finished or skipped.
    bool toldTray;    // The notification-area icon's first tip was shown.
    // After the Xbox's FTP server comes back, the longest wait for the Xbox
    // to show it's online before game folders are written (see WatchLoop).
    double onlineWait, removeWait;
    // How often the games installed on a console are looked at again, so one
    // installed or deleted there (in Aurora, over FTP) gets or loses its tile.
    // They're also looked at when Aurora starts or a game ends; this is for a
    // change in Aurora without either, and is slow so FTP is left alone.
    double installedEvery;
    double pingSeconds;  // How often each console is pinged to see it's still on (PingLoop); 0: never.
    // Backups of the settings (BackupLoop): every so many days (0: only by
    // hand), keeping the newest so many but those made by hand.
    int backupEvery, backupKeep;
    // Updates (UpdateLoop): whether to look for them, install them by
    // themselves (NetDisc360.exe), and count test versions (pre-releases) too.
    bool updateCheck, updateAuto, updatePrerelease;
    std::string releasesFile;  // --releases: GitHub's list of releases from this file instead (for the tests).
    // Games installed on a console get no tile (see installed.h); they're
    // looked for in these FTP folders (semicolons between) and their drives'
    // Games on Demand. With skipInstalled off they get one, whose launcher
    // asks which copy to play (local_copy in its netiso.ini).
    bool skipInstalled;
    std::string installedFolders;
    // Aurora's scripts (see aurora.h): the cleanup script and the filter that
    // hides the PC games while the server is off, with its marker file; and
    // Aurora restarted (only while it's on screen) when that filter shows the
    // other state than the server is in.
    bool auroraScripts, restartAurora;
    // Aurora's filter script also takes the games whose tile is gone off its
    // list as Aurora starts (see OnlineScript in aurora.h), without asking.
    bool tidyAurora;
    // A profile for each new name on the LAN party's guest list, made by
    // itself (MakeProfilesSoon); --no-auto-profiles (the tests) leaves that
    // to the page's Make profiles.
    bool autoProfiles;
    // "Set up this console": the plugin set (file names in slot order) and the
    // folder on this computer with the plugin files (see ConsoleSetup).
    std::string pluginSet, pluginKit;
    // Aurora's web server (Aurora's settings, HTTP server), to start games and restart Aurora.
    std::string auroraWebUser, auroraWebPassword;
    int auroraWebPort;
    bool followAddress;  // NetISO.xex.txt names this computer again when its address changed (FollowAddress).
    bool keepAwake;      // Windows doesn't sleep while a console plays (AwakeLoop).
    int autoOffMinutes;  // A console is turned off this long after its last game ended (AutoOff); 0: never.
    int xbdmPort;        // The consoles' debug monitor (xbdm), which turns them off; --xbdm-port for the tests.
    // Each console's own name (see ConsoleName in aurora.h) is read from its
    // media sharing on this port (--name-port for the tests), and shown on
    // its screen when Aurora starts, with showName (through JRPC2).
    int namePort;
    bool showName;
    // Wake-on-LAN (RefreshWake): whether each console gets wake.ini, so its
    // launcher can wake this computer, and the MAC address to wake instead
    // of the adapter's own ("" for that).
    bool wake;
    std::string wakeMac;
    // Game saves (SaveLoop): backed up after each game, keeping the newest
    // so many of each game from each console; saveDelay: seconds after the
    // console is back in Aurora; saveRetry: seconds after a backup that
    // failed, for its one more try.
    bool saveBackup;
    int saveKeep;
    double saveDelay, saveRetry;
    // Saves follow the profile (FollowConsole): newer saves of a profile go
    // onto a console that has that profile when it's in Aurora.
    bool saveFollow;
    // Sync between computers (SyncLoop, sync.h): the sync Worker's address,
    // this computer's key there (kept protected like the passwords), and its
    // device id and name there. No key: no sync.
    std::string syncUrl, syncKey, syncId, syncName;
    // Anonymous usage statistics (StatsLoop, stats.h): "" until the user was
    // asked, then "yes" or "no"; the random install id (only while yes); and
    // the statistics Worker's address (--stats-url for the tests).
    std::string statsShare, statsId, statsUrl;
    std::string xboxUnity;  // XboxUnity's API (see titleupdates.h); --xboxunity for the tests.
    // Microsoft's servers that still have each title's icon (see GodArt):
    // download.xbox.com's address, then image.xboxlive.com's after a ;, or
    // one for both; --xbox-images for the tests ("" for none).
    std::string xboxImages;
    // Title updates looked for by themselves (TuAutoLoop): each game here on
    // XboxUnity and each console checked about once a day, the first time
    // tuAutoDelay seconds after the server started; one that failed is
    // tried again tuAutoRetry seconds later (an hour; less only for the tests).
    bool tuAuto;
    double tuAutoDelay, tuAutoRetry;
    // Where title updates are kept on this computer (the downloads, XboxUnity's
    // lists and each console's last check): a folder the user chooses. Empty:
    // not chosen yet, and nothing of title updates runs until it is.
    std::string tuFolder;
    int tuAutoHour;   // The hour of the day (0 to 23) the daily look-up is due from.
    bool tuAhead;     // After a look-up, each game's newest update is downloaded here, so putting it on a console needs no download.
    bool tuPush;      // A console in Aurora that is behind gets the newest by itself.
    // How a console the dashboard sets nothing for gets each game (see TileChoice): folder, god or none.
    std::string tileMode;
    Options() : ftpUser("xboxftp"), ftpPassword("xboxftp"), xboxFolder(DefaultXboxFolder), aurora("/Hdd1/Apps/Aurora"), webAddress("127.0.0.1"),
                port(IsvrPort), ftpPort(21), webPort(WebPort), push(true), filter(true), scan(true), verbose(false), pushOnce(false),
                webLan(false), setupDone(false), wizardDone(false), toldTray(false), onlineWait(120), removeWait(60), installedEvery(300), pingSeconds(30),
                backupEvery(7), backupKeep(5), updateCheck(true), updateAuto(false), updatePrerelease(false),
                skipInstalled(true), installedFolders("/Hdd1/Games"), auroraScripts(true), restartAurora(true), tidyAurora(false), autoProfiles(true),
                pluginSet("NetISO.xex, NetIsoTiles.xex, xbdm.xex, AutoDNS.xex, JRPC2.xex"),
                auroraWebUser("xboxhttp"), auroraWebPassword("xboxhttp"), auroraWebPort(9999), followAddress(true), keepAwake(true), autoOffMinutes(0), xbdmPort(XbdmPort),
                namePort(ConsoleNamePort), showName(true), wake(true), saveBackup(true), saveKeep(10), saveDelay(10), saveRetry(60), saveFollow(true),
                statsUrl("https://netdisc360-stats.isdahl.workers.dev"), xboxUnity("https://xboxunity.net/Resources/Lib"), xboxImages("http://download.xbox.com;http://image.xboxlive.com"),
                tuAuto(true), tuAutoDelay(300), tuAutoRetry(3600), tuAutoHour(4), tuAhead(true), tuPush(false), tileMode("folder") {}
};
// The dashboard changes the settings while the server runs, so they're read
// with Current() (a copy) and changed under SettingsLock.
Options Settings;
std::mutex SettingsLock;
Options Current() { std::lock_guard<std::mutex> hold(SettingsLock); return Settings; }
// 8 hex digits, as Title IDs and Media IDs are written, and back (ok: it was).
DWORD HexName8(const std::string& text, bool& ok) {
    ok=text.size()==8;
    DWORD v=0;
    for(size_t i=0;i<text.size() && ok;++i) {
        char c=text[i];
        int d=c>='0' && c<='9' ? c-'0' : c>='a' && c<='f' ? c-'a'+10 : c>='A' && c<='F' ? c-'A'+10 : -1;
        if(d<0) ok=false; else v=(v<<4)|DWORD(d);
    }
    return v;
}
std::string Hex8(DWORD v) { char text[12]; _snprintf_s(text,sizeof(text),_TRUNCATE,"%08X",(unsigned)v); return text; }


// NetDisc360's own folder on a console: Hdd1:\Apps\NetDisc360, or, when the
// game folders aren't on the hard drive, the NetDisc360 folder next to them
// (as in Hdd1:\NetISO before). The tile launcher looks in both.
std::string XboxAppFolder(const Options& o) {
    return !_strnicmp(o.xboxFolder.c_str(),"/Hdd1/",6) ? std::string(HddAppFolder) : o.xboxFolder+"/"+HelperFolder;
}
// Whether the game folders are where NetDisc360 puts them unless told
// otherwise, so a console's tiles in OldXboxFolder are moved there.
bool DefaultLayout(const Options& o) { return !_stricmp(o.xboxFolder.c_str(),DefaultXboxFolder); }

std::vector<unsigned char> Launcher, Boot;
std::vector<unsigned char> WheelApp;  // NetDiscParty.xex, built in, to put on a console that hasn't got it (OpenWheel).
bool CanPush;         // A launcher is built in (or given), so game folders can be written.
bool InTray;          // NetDisc360.exe behind its notification-area icon (tray.cpp).
bool PasswordFixed;   // The dashboard's password comes from NETDISC_WEB_PASSWORD.
bool InDocker;        // In the Docker image (NETDISC_DOCKER), which is updated by pulling it.
// Settings the first start got from its command line or environment (in
// Docker, the NETDISC_* variables), which the setup wizard shows as filled in.
struct Preset { bool folders, xboxes, ftp; } Given;
double StartedAt;
std::atomic<long long> GameStarts(0);  // Mounts of a game by a console, for /metrics.
// Raised each time what's known of title updates changes (XboxUnity's lists,
// a console's check), so the dashboard asks for them again.
std::atomic<long long> TuVersion(0);
struct Options;
std::string TuFolderSuggestion(const Options& o);
void TuFolderChanged(const std::string& from, const std::string& to);
// The command line's options, under the settings file's: what a restored
// backup's settings go over (Reload).
Options CommandLine;
// The version before an update and the one installed, kept in the settings
// file until the new version has started and said so. Should the old one
// start instead (the new one didn't, and was swapped back), the new one is
// skipped by automatic updates (UpdateSkip).
std::string UpdatedFrom, UpdateTo, UpdateSkip;
// The backup of the settings made just before that update (update_backup).
std::string UpdateBackup;
// The versions this copy has run, oldest first, for the dashboard's update
// history (update_history, under SettingsLock). how: app (NetDisc360
// installed it), other (put in place another way: by hand, or a new Docker
// image), first (the first start) or failed (it didn't start, so from was
// put back).
struct Installed { std::string version, from, how, backup; long long at; };
std::vector<Installed> UpdateHistory;
enum { HistoryKeep = 20 };
// Raised by a settings change that needs every console's game folders checked again.
std::atomic<int> PushGeneration(0);
// When the game folders were last changed on the dashboard, in Now() ms: like
// a start, it holds back removals for removeWait (see WatchLoop).
std::atomic<long long> FoldersChangedAt(0);
// Whether a game folder couldn't be read at the latest look (a drive or share
// that isn't there): its games only seem gone then, so no game folder is
// removed from a console meanwhile (see PushTo). MissingFolders, under
// MissingLock, lists them for the log.
std::atomic<bool> FoldersMissing(false);
std::mutex MissingLock;
std::string MissingFolders;

// The log, and what the dashboard shows of it --------------------------------

struct LogLine { long long id; std::string text; };
std::mutex LogLock;
std::deque<LogLine> LogLines;  // The latest, for the dashboard.
long long LogCount;
// The log is kept on disk too, a file a day in the logs folder beside the
// settings file (see StartLogFile), so what happened before a restart or with
// the window closed can still be read. LogDays files are kept.
const int LogDays = 14;
std::string LogFolder;  // UTF-8; empty: no file.
FILE* LogFile;
int LogFileDay = -1;

// Under LogLock: the file for the day of local, opened when the day changes.
void LogToFile(const struct tm& local, const std::string& line) {
    if(LogFolder.empty()) return;
    int day=(local.tm_year+1900)*10000+(local.tm_mon+1)*100+local.tm_mday;
    if(day!=LogFileDay || !LogFile) {
        if(LogFile) fclose(LogFile);
        char name[40]; _snprintf_s(name,sizeof(name),_TRUNCATE,"netdisc-%04d-%02d-%02d.log",local.tm_year+1900,local.tm_mon+1,local.tm_mday);
        LogFile=config::Open(LogFolder+name,"ab");
        LogFileDay=day;
        if(!LogFile) { LogFolder.clear(); return; }  // Not writable: the dashboard still has it.
    }
    fwrite(line.data(),1,line.size(),LogFile);
    fputc('\n',LogFile);
    fflush(LogFile);
}

void Log(const char* format, ...) {
    char text[2048];
    va_list a; va_start(a,format); _vsnprintf_s(text,sizeof(text),_TRUNCATE,format,a); va_end(a);
    time_t now=time(NULL); struct tm local;
#ifdef _WIN32
    localtime_s(&local,&now);
#else
    localtime_r(&now,&local);
#endif
    char stamp[16]; _snprintf_s(stamp,sizeof(stamp),_TRUNCATE,"%02d:%02d:%02d",local.tm_hour,local.tm_min,local.tm_sec);
    std::lock_guard<std::mutex> hold(LogLock);
    printf("%s %s\n",stamp,text);
    fflush(stdout);
    LogLine line = {++LogCount, std::string(stamp)+" "+text};
    LogToFile(local,config::ToUtf8(line.text));
    LogLines.push_back(line);
    if(LogLines.size()>LogKeep) LogLines.pop_front();
}

// Starts keeping the log in folder (UTF-8, with its separator), with what was
// logged before this; deletes the files older than LogDays days.
void StartLogFile(const std::string& folder) {
    if(folder.empty() || !config::MakeFolder(folder)) return;
    std::vector<config::Entry> files=config::Files(folder);
    std::vector<std::string> logs;
    for(size_t i=0;i<files.size();++i)
        if(files[i].name.size()==22 && files[i].name.compare(0,8,"netdisc-")==0 && files[i].name.compare(18,4,".log")==0) logs.push_back(files[i].name);
    std::sort(logs.begin(),logs.end());
    for(size_t i=0;i+LogDays<logs.size();++i) config::RemoveFile(folder+logs[i]);
    time_t now=time(NULL); struct tm local;
#ifdef _WIN32
    localtime_s(&local,&now);
#else
    localtime_r(&now,&local);
#endif
    std::lock_guard<std::mutex> hold(LogLock);
    LogFolder=folder;
    char stamp[64]; _snprintf_s(stamp,sizeof(stamp),_TRUNCATE,"----- %04d-%02d-%02d, NetDisc360 started -----",local.tm_year+1900,local.tm_mon+1,local.tm_mday);
    LogToFile(local,stamp);
    for(size_t i=0;i<LogLines.size();++i) LogToFile(local,config::ToUtf8(LogLines[i].text));
}

// What happened, in a few words, for the dashboard's activity list.
enum EventKind { EventInfo, EventGood, EventPlay, EventXbox, EventWarning };
const char* const EventKinds[] = {"info", "good", "play", "xbox", "warning"};
struct Happening { long long id, time; int kind; std::string text; };
std::mutex EventLock;
std::deque<Happening> Events;
long long EventCount;

void Event(int kind, const char* format, ...) {
    char text[1024];
    va_list a; va_start(a,format); _vsnprintf_s(text,sizeof(text),_TRUNCATE,format,a); va_end(a);
    std::lock_guard<std::mutex> hold(EventLock);
    Happening h = {++EventCount, (long long)time(NULL), kind, text};
    Events.push_back(h);
    if(Events.size()>EventKeep) Events.pop_front();
}

std::string Lower(std::string text) {
    for(size_t i=0;i<text.size();++i) text[i]=char(tolower((unsigned char)text[i]));
    return text;
}

std::string WithoutIso(const std::string& name) {
    return name.size()>4 && !_stricmp(name.c_str()+name.size()-4,".iso") ? name.substr(0,name.size()-4) : name;
}

// Files ----------------------------------------------------------------------

// A folder as given, without the slashes at its end: "D:\" stays a drive's
// top, not D:'s current folder.
std::string CleanFolder(std::string folder) {
    while(folder.size()>1 && (folder[folder.size()-1]=='/' || folder[folder.size()-1]=='\\')) folder.erase(folder.size()-1);
    if(folder.size()==2 && folder[1]==':') folder+='\\';
    return folder;
}

bool SameFolder(const std::string& a, const std::string& b) {
#ifdef _WIN32
    return !_stricmp(a.c_str(),b.c_str());
#else
    return a==b;
#endif
}

// Whether path is inside folder.
bool Within(const std::string& path, const std::string& folder) {
    if(path.size()<=folder.size()) return false;
#ifdef _WIN32
    if(_strnicmp(path.c_str(),folder.c_str(),folder.size())) return false;
#else
    if(path.compare(0,folder.size(),folder)) return false;
#endif
    char last=folder[folder.size()-1], next=path[folder.size()];
    return last=='/' || last=='\\' || next=='/' || next=='\\';
}

// The discs (ISOs, extracted games, GOD packages) are found and read in discs.cpp.

// The games as the dashboard shows them: the latest list, and the size of
// each extracted game (counted by SizeLoop, since that reads every folder).
std::mutex GamesListLock;
std::vector<IsoFile> GamesList;
std::map<std::string,std::pair<long long,U64> > FolderSizes;  // Path: the default.xex time it was counted for, and the bytes.
long long GamesVersion;  // Changes with either, or with the conflicts.
bool GamesScanned;       // The folders were read once.
// WatchLoop looks at the folders every second, or, where that takes long (a
// NAS, a slow share, a big library), less often: ScanEffort times as long
// as the last look took, at most ScanMostSeconds apart, so a NAS's disks can
// sleep. ScanSoon has it look again at once (a change on the dashboard, or a
// console asking for a game the latest look didn't find).
const double ScanEffort = 10, ScanMostSeconds = 30;
std::atomic<bool> ScanSoon(false);

// Games that are in the folders more than once. Each is a conflict: every
// copy of one game (Title ID and disc), and the one served. Until the user
// chooses a copy on the dashboard, the server serves one by itself (an ISO
// over a GOD package over a folder) and the conflict is open: the dashboard
// shows it, and on Windows the icon says so once. A choice is kept in the
// settings file with the copies there were then, so a copy that turns up
// later, or the chosen one going, opens the conflict again.
struct Choice { std::string path; std::set<std::string> copies; };  // The chosen copy, and CopyId of each copy then.
struct Conflict { std::string key, name; IsoFile served; std::vector<IsoFile> copies; bool chosen, open; };
std::mutex DuplicatesLock;
std::map<std::string,Choice> Choices;     // By ConflictKey, under DuplicatesLock.
std::vector<Conflict> Conflicts;          // The latest, served copy first in each, under DuplicatesLock.
std::string DuplicatesReported, ConflictsShown;
std::set<std::string> Announced;          // Open conflicts already announced (key and copies).

std::string ConflictKey(const IsoFile& disc) {
    char key[16]; _snprintf_s(key,sizeof(key),_TRUNCATE,"%08X-%d",disc.titleId,disc.disc);
    return key;
}
// A short name for a copy's path, for the settings file.
std::string CopyId(const std::string& path) {
    unsigned int h=2166136261u;
    for(size_t i=0;i<path.size();++i) { h^=(unsigned char)path[i]; h*=16777619u; }
    char id[12]; _snprintf_s(id,sizeof(id),_TRUNCATE,"%08x",h);
    return id;
}

// Where a disc is, as the user would remove it: a GOD package by its Title ID folder.
std::string Location(const IsoFile& disc) {
    if(disc.kind!=DiscGod) return disc.path;
    std::string path=disc.path;
    for(int i=0;i<2;++i) { size_t at=path.find_last_of("/\\"); if(at!=std::string::npos) path.erase(at); }
    return path+" (GOD package)";
}

std::string Count(int n, const char* one, const char* many);
std::string Number(long long n);
std::vector<std::string> PluginSetNames(const std::string& text);

// Brings Conflicts up to date with what Isos() found, under DuplicatesLock,
// and tells about conflicts that are newly open.
void NoteConflicts(const std::vector<IsoFile>& dropped, const std::vector<IsoFile>& kept) {
    std::map<std::string,Conflict> found;
    for(size_t i=0;i<dropped.size();++i) {
        Conflict& c=found[ConflictKey(kept[i])];
        if(c.copies.empty()) { c.key=ConflictKey(kept[i]); c.served=kept[i]; c.name=WithoutIso(kept[i].name); c.copies.push_back(kept[i]); }
        c.copies.push_back(dropped[i]);
    }
    std::vector<Conflict> now;
    std::vector<std::string> fresh;
    std::set<std::string> announced;
    std::string shown;
    for(std::map<std::string,Conflict>::iterator f=found.begin();f!=found.end();++f) {
        Conflict& c=f->second;
        std::string copies;
        for(size_t i=0;i<c.copies.size();++i) copies+="|"+CopyId(c.copies[i].path);
        std::map<std::string,Choice>::const_iterator choice=Choices.find(c.key);
        c.chosen=choice!=Choices.end() && choice->second.path==c.served.path;
        c.open=!c.chosen;
        for(size_t i=0;i<c.copies.size() && !c.open;++i) c.open=!choice->second.copies.count(CopyId(c.copies[i].path));
        shown+=c.key+copies+(c.open ? "?" : "")+c.served.path+"\n";
        if(c.open) {
            announced.insert(c.key+copies);
            if(!Announced.count(c.key+copies)) fresh.push_back(c.name);
        }
        now.push_back(c);
    }
    std::sort(now.begin(),now.end(),[](const Conflict& a, const Conflict& b) { return _stricmp(a.name.c_str(),b.name.c_str())<0; });
    Conflicts.swap(now);
    Announced.swap(announced);
    if(shown!=ConflictsShown) {
        ConflictsShown=shown;
        std::lock_guard<std::mutex> hold(GamesListLock);
        ++GamesVersion;
    }
    if(fresh.empty()) return;
    std::string text=fresh.size()==1 ? fresh[0]+" is in your folders more than once"
                                     : Count(int(fresh.size()),"game is","games are")+" in your folders more than once";
    Event(EventWarning,"%s. Choose which copy to play on the Games page.",text.c_str());
#ifdef _WIN32
    if(InTray) Notify("Choose which copy to play",config::ToUtf8(text)+". Click here to choose.");
#endif
}

// The Title ID the launcher XEX carries as built (FFFF4E49, "NI").
const DWORD LauncherTitleId=0xFFFF4E49;

// The disc map, discs.ini next to the settings file (see discmap.h); in
// memory only without a settings file.
DiscMap Map;
std::mutex MapLock;
std::string DiscMapPath(const std::string& configPath) {
    if(configPath.empty()) return std::string();
    size_t cut=configPath.find_last_of("/\\");
    return (cut==std::string::npos ? std::string() : configPath.substr(0,cut+1))+"discs.ini";
}
// What the disc map says each disc is; a game on more than one disc that
// the map doesn't have yet is added to it. The map has the last word on
// install discs: only a play disc needs one, or a disc the game goes on to
// after it (Wolfenstein's), and only from an install or content disc.
void MapDiscs(std::vector<IsoFile>& isos) {
    std::string path=DiscMapPath(Current().configPath),error;
    std::vector<std::string> problems,added;
    {
        std::lock_guard<std::mutex> hold(MapLock);
        Map.Load(path,problems);
        Map.Learn(isos,added,error);
        Map.Apply(isos);
    }
    for(size_t i=0;i<problems.size();++i) Log("Disc map %s, %s; that line is left out.",config::FromUtf8(path).c_str(),problems[i].c_str());
    for(size_t i=0;i<added.size();++i) Log("Disc map: added %s.",added[i].c_str());
    if(!error.empty()) Log("Disc map: %s; the games just added are kept until the server stops.",error.c_str());
    for(size_t i=0;i<isos.size();++i) {
        IsoFile& d=isos[i];
        if(d.installDisc.empty()) continue;
        const IsoFile* carrier=NULL;
        for(size_t k=0;k<isos.size() && !carrier;++k) if(isos[k].name==d.installDisc) carrier=&isos[k];
        bool fits=(d.role.empty() || d.role=="play" || d.role=="next") &&
                  (!carrier || carrier->role.empty() || carrier->role=="install" || carrier->role=="content");
        if(!fits) d.installDisc.clear();
    }
}

// A game folder that had games and has none now, though it can be read: a
// NAS share or a drive that isn't mounted, so the empty folder under it shows
// (or a USB drive's letter now on another drive). Its games only seem gone,
// so it counts as missing and no game is removed meanwhile. A folder emptied
// on purpose: removing it from the list, or a restart, lets its tiles go.
std::map<std::string,size_t> FolderGames;  // The most games each folder had since the start, under MissingLock.
std::set<std::string> EmptiedFolders;      // Those that have none now, under MissingLock.
bool Emptied(const std::string& folder, size_t games) {
    std::lock_guard<std::mutex> hold(MissingLock);
    size_t& most=FolderGames[folder];
    most=std::max(most,games);
    return !games && most;
}

// ISOs shorter than their files say (see discs.h), told about once each.
std::set<std::string> ToldIncomplete;  // Under MissingLock.
void NoteIncomplete(const std::vector<IsoFile>& isos) {
    std::set<std::string> now;
    for(size_t i=0;i<isos.size();++i) if(isos[i].incomplete) now.insert(isos[i].path);
    std::vector<std::string> fresh;
    {
        std::lock_guard<std::mutex> hold(MissingLock);
        for(std::set<std::string>::const_iterator p=now.begin();p!=now.end();++p) if(!ToldIncomplete.count(*p)) fresh.push_back(*p);
        ToldIncomplete.swap(now);
    }
    for(size_t i=0;i<fresh.size();++i) {
        Log("%s is shorter than the files on it say: it was cut off (a download or copy that stopped). A game crashes where it reads the missing part; copy it again.",fresh[i].c_str());
        size_t cut=fresh[i].find_last_of("/\\");
        Event(EventWarning,"%s is incomplete; copy it again",WithoutIso(cut==std::string::npos ? fresh[i] : fresh[i].substr(cut+1)).c_str());
    }
}

// Everything in the folders, each game once. A game that is there more than
// once is reported (once, until that changes) so the copies can be removed or
// one of them chosen.
std::vector<IsoFile> Isos() {
    std::vector<std::string> folders=Current().folders;
    std::vector<IsoFile> isos;
    std::set<std::string> paths;
    std::string missing;
    std::set<std::string> emptied;
    for(size_t i=0;i<folders.size();++i) {
        std::string folder=folders[i];
        if(folder.size()==3 && folder[1]==':') folder+='.';  // "D:\." for the top of D:.
        std::vector<IsoFile> found;
        if(!FindIsos(folder,found)) {
            std::string why=nia::FolderProblem(folders[i]);
            missing+="  "+folders[i]+(why.empty() ? std::string() : " ("+why+")")+"\n";
        }
        else if(Emptied(folders[i],found.size())) { missing+="  "+folders[i]+" (it had games, and has none now)\n"; emptied.insert(folders[i]); }
        // A folder inside another one listed finds the same discs again.
        for(size_t k=0;k<found.size();++k) if(paths.insert(found[k].path).second) isos.push_back(found[k]);
    }
    FoldersMissing=!missing.empty();
    {
        std::lock_guard<std::mutex> hold(MissingLock);
        EmptiedFolders.swap(emptied);
        if(missing!=MissingFolders) {
            if(!missing.empty()) Log("Can't read these game folders; until they're back, no game is removed from the consoles:\n%s",missing.substr(0,missing.size()-1).c_str());
            else Log("Every game folder can be read again.");
            MissingFolders=missing;
        }
    }
    ReadTitles(isos);
    NoteIncomplete(isos);
    // The launcher's own build (NetISO Sync, in a build folder that is also
    // served) has default.xex too, with the launcher's Title ID; it's no game.
    for(size_t i=isos.size();i-->0;) if(isos[i].kind==DiscFolder && isos[i].titleId==LauncherTitleId) isos.erase(isos.begin()+i);
    std::lock_guard<std::mutex> hold(DuplicatesLock);
    std::set<std::string> chosen;
    for(std::map<std::string,Choice>::const_iterator c=Choices.begin();c!=Choices.end();++c) chosen.insert(c->second.path);
    std::vector<IsoFile> dropped,kept;
    DropDuplicates(isos,dropped,kept,chosen);
    UniqueNames(isos);
    LinkInstallDiscs(isos);
    MapDiscs(isos);
    for(size_t i=0;i<kept.size();++i)  // With the names just given.
        for(size_t k=0;k<isos.size();++k) if(isos[k].path==kept[i].path) { kept[i]=isos[k]; break; }
    std::string report;
    for(size_t i=0;i<dropped.size();++i) {
        char line[96]; _snprintf_s(line,sizeof(line),_TRUNCATE,"Title ID %08X, disc %d",dropped[i].titleId,dropped[i].disc);
        report+="  "+Location(dropped[i])+"\n    is the same game as "+Location(kept[i])+" ("+line+"); only that one is served.\n";
    }
    if(report!=DuplicatesReported) {
        DuplicatesReported=report;
        if(!report.empty()) {
            report.erase(report.size()-1);
            Log("%d game(s) are here more than once. Choose which copy to play on the dashboard's Games page, or remove the extra copies:\n%s",int(dropped.size()),report.c_str());
        }
    }
    NoteConflicts(dropped,kept);
    return isos;
}

// A mount of a name that isn't in the latest list looks through the game
// folders right away (a game copied in a moment ago starts at once), but at
// most every 30 s: a tile whose game was removed shouldn't have every try
// read a whole NAS library on the console's connection. Otherwise the next
// scan finds it.
std::atomic<long long> LookedForMissingAt(-1000000);
bool MayLookNow() {
    long long now=(long long)(Now()*1000), last=LookedForMissingAt;
    return now-last>=30000 && LookedForMissingAt.compare_exchange_strong(last,now);
}

// The games WatchLoop found at its latest look at the folders, so a console
// listing or mounting doesn't have them all read again (over a network, that
// takes a while); the folders themselves before the first look.
std::vector<IsoFile> LatestGames() {
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        if(GamesScanned) return GamesList;
    }
    return Isos();
}

// When the server first saw each game (by its served name), for Aurora's
// "Recently added" filter. Kept in first-seen.txt beside the settings
// ("<time()>\t<name>" lines); the games there when the file is first made
// count as old (0), so only games added after that are new.
std::mutex FirstSeenLock;
std::map<std::string,long long> FirstSeen;  // Under FirstSeenLock.
bool FirstSeenLoaded=false;
std::string FirstSeenPath(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"first-seen.txt"; }
void NoteFirstSeen(const std::vector<IsoFile>& isos) {
    if(isos.empty()) return;
    std::string path=FirstSeenPath(Current());
    std::lock_guard<std::mutex> hold(FirstSeenLock);
    bool fresh=false;
    if(!FirstSeenLoaded) {
        FirstSeenLoaded=true;
        std::string text;
        if(!path.empty() && config::ReadFile(path,text,16<<20)) {
            for(size_t at=0;at<text.size();) {
                size_t end=text.find('\n',at); if(end==std::string::npos) end=text.size();
                std::string line=text.substr(at,end-at); at=end+1;
                if(!line.empty() && line[line.size()-1]=='\r') line.erase(line.size()-1);
                size_t tab=line.find('\t');
                if(tab!=std::string::npos) FirstSeen[line.substr(tab+1)]=atoll(line.substr(0,tab).c_str());
            }
        } else fresh=true;
    }
    long long now=(long long)time(NULL);
    bool changed=fresh;
    for(size_t i=0;i<isos.size();++i)
        if(!FirstSeen.count(isos[i].name)) { FirstSeen[isos[i].name]=fresh ? 0 : now; changed=true; }
    if(!changed || path.empty()) return;
    std::string text;
    for(std::map<std::string,long long>::const_iterator f=FirstSeen.begin();f!=FirstSeen.end();++f) {
        char number[24]; _snprintf_s(number,sizeof(number),_TRUNCATE,"%lld\t",f->second);
        text+=number+f->first+"\n";
    }
    config::WriteFile(path,text,false);
}
// The games first seen in the last days, as names.
std::set<std::string> SeenSince(long long since) {
    std::set<std::string> out;
    std::lock_guard<std::mutex> hold(FirstSeenLock);
    for(std::map<std::string,long long>::const_iterator f=FirstSeen.begin();f!=FirstSeen.end();++f) if(f->second>=since) out.insert(f->first);
    return out;
}

// What the push compares: an ISO that is still being copied keeps changing.
std::string Fingerprint(const std::vector<IsoFile>& isos) {
    std::string text;
    for(size_t i=0;i<isos.size();++i) {
        char line[64]; _snprintf_s(line,sizeof(line),_TRUNCATE,"|%llu|%lld\n",(unsigned long long)isos[i].size,isos[i].modified);
        // And what the disc map says, so an edit to discs.ini reaches the
        // dashboard and the tiles without a restart.
        text+=isos[i].path+"|"+isos[i].role+"|"+isos[i].roleLabel+"|"+isos[i].installDisc+line;
    }
    return text;
}

// The NetISO server ----------------------------------------------------------

bool Loopback(DWORD address) { return (ntohl(address)>>24)==127; }
// Whether the game folders of the console at address are kept up to date.
bool FromXbox(DWORD address) {
    std::lock_guard<std::mutex> hold(SettingsLock);
    if(Settings.xboxes.empty()) return !Loopback(address);
    return std::find(Settings.xboxes.begin(),Settings.xboxes.end(),address)!=Settings.xboxes.end();
}

// A console that uses this server: one given with --xbox, or any that
// connects. Several can play at once, each with its own disc; each gets its
// game folders kept up to date (WatchLoop) and its numbers shown on the
// dashboard.
struct Console {
    DWORD address;
    char text[16];
    std::atomic<bool> push;            // FromXbox.
    // When it last connected or sent a NetISO request (its plugin or a
    // launcher), in Now() milliseconds. Those connections start on the Xbox,
    // so they show its own network is up (see WatchLoop).
    std::atomic<long long> seenAt;
    std::atomic<int> connections;
    std::atomic<U64> sent;             // Bytes of game data sent to it.
    std::atomic<int> ftp;              // Its Aurora's FTP server: 0 not tried, 1 not answering, 2 answers.
    std::atomic<long long> synced;     // When its game folders were last brought up to date (time()).
    // Under ConsoleLock:
    std::string mounted;
    double rate[RateSeconds];          // Bytes per second, by second (RateLoop): rate[s % RateSeconds] is for second s,
    long long rateSecond[RateSeconds]; // which is in rateSecond.
    U64 counted;                       // sent at the last second counted.
    long long hiddenAt;                // Forgotten on the dashboard when last seen at this seenAt; -2: not.
    mutable std::deque<Happening> recent;  // Its latest events (XboxEvent), for its card on the dashboard.
    // Back in Aurora since its latest game (AuroraLoop). NetISO keeps its
    // connection and disc after a game ends, so only Aurora's FTP server,
    // which never runs during a game, tells.
    std::atomic<bool> inAurora;
    std::atomic<U64> sentInAurora;     // sent when it got back.
    std::atomic<long long> probeAt;    // When AuroraLoop next tries its FTP port, in Now() milliseconds.
    // PingLoop's pings: the latest answer's round trip in ms (-1: none yet),
    // whether the latest ping was answered and any ever was, the misses in a
    // row, and offline: it answered before, then stopped (see PingLoop).
    std::atomic<int> pingMs, missed;
    std::atomic<bool> answers, answered, offline;
    std::atomic<bool> toldNoPings;     // "Doesn't answer pings, but ..." was logged since its last answer.
    std::atomic<long long> answeredAt, offlineAt, pingAt;  // In Now() milliseconds.
    std::atomic<long long> suspectAt;  // When its connections got a quick keepalive; 0: they didn't.
    std::set<SOCKET> sockets;          // Its NetISO connections, under ConsoleLock.
    // From its latest push, under ConsoleLock: its game folders by the
    // listed name of their disc (lower case), and the games installed on it.
    std::map<std::string,std::string> tiles;
    std::vector<InstalledGame> installed;
    // Raised when it's back in Aurora (after a game, or turned on again),
    // and when its first NetISO connection comes (Aurora starting, its
    // plugin listing the games): its push thread looks at what's installed
    // on it again, and writes its game folders again if that changed, so a
    // game installed since loses its tile and one deleted gets it back (see
    // PushTo).
    std::atomic<bool> recheck;
    // Its own name and fixed id (see ConsoleName in aurora.h; "" until read),
    // under ConsoleLock, and when NamesLoop last tried (Now() milliseconds).
    std::string name;
    consoleid::Identity identity;
    std::atomic<long long> nameAt;
    // This server's FTP sessions with it now (see Busy): Aurora is never
    // restarted while one is open (see SafeToRestart).
    std::atomic<int> busy;
    // The title updates its Aurora has (see LookTitleUpdates), under
    // ConsoleLock: as last read (time() then; 0: never), and why the latest
    // look failed ("" if it didn't).
    std::vector<TitleUpdate> titleUpdates;
    long long titleUpdatesRead;
    std::string titleUpdatesError;
    // Held while they're looked at, so one look at a time (its push thread,
    // Start on all); taken before ConsoleLock. Under it, what the looks keep
    // of Aurora's databases, content.db [0] and settings.db [1]: the listing
    // (size and time) whose copy was read, and the one last listed and since
    // when (Now()); the tables as read; what the log last said.
    std::mutex updatesLock;
    std::string dbRead[2], dbListed[2];
    double dbListedAt[2];
    std::vector<TitleUpdate> dbUpdates;
    std::vector<long long> dbActive;
    std::string toldUpdates;
    // A game started from the dashboard (StartOn), until it's seen back in
    // Aurora: when (Now() milliseconds; 0: none), and whether Aurora's FTP
    // server stopped answering since, as it does while a game runs (see
    // FollowLaunch). Its listed name, under ConsoleLock: its saves are backed
    // up once it ends.
    std::atomic<long long> launchedAt;
    std::atomic<bool> launchLeft;
    std::string launchedGame;
    // Its Games on Demand tiles (see GodTiles): their game folders in
    // GodHome, by the listed name of their disc (lower case), and the
    // packages of NetDisc360's that it has.
    std::map<std::string,std::string> godTiles;
    std::vector<InstalledGame> godPackages;
    // NetDisc360's marker for Aurora's "Hide PC games while NetDisc360 is
    // off" filter is on it (see aurora.h), so quitting deletes it.
    std::atomic<bool> marked;
    // The game it plays (for the play history), under ConsoleLock: its
    // listed name without .iso ("" for none), Title ID and since when (Now()).
    std::string game;
    DWORD gameTitle;
    double gameSince;
    // When its latest game ended (it was back in Aurora), in Now()
    // milliseconds; 0 once it turned off, or plays again (see AutoOff).
    std::atomic<long long> gameEndedAt;
    // While its game folders are being brought up to date: of how many games
    // (0: not now) Sync has looked at how many, for the dashboard.
    mutable std::atomic<int> pushDone, pushTotal;
    explicit Console(DWORD at) : address(at), push(FromXbox(at)), seenAt(-1), connections(0), sent(0), ftp(0), synced(0), counted(0), hiddenAt(-2),
                                 inAurora(false), sentInAurora(0), probeAt(0), pingMs(-1), missed(0), answers(false), answered(false), offline(false), toldNoPings(false),
                                 answeredAt(-1), offlineAt(0), pingAt(0), suspectAt(0), recheck(false), nameAt(0), busy(0), titleUpdatesRead(0), launchedAt(0), launchLeft(false),
                                 marked(false), gameTitle(0), gameSince(0), gameEndedAt(0), pushDone(0), pushTotal(0) {
        AddressText(at,text,sizeof(text));
        dbListedAt[0]=dbListedAt[1]=0;
        for(int i=0;i<RateSeconds;++i) { rate[i]=0; rateSecond[i]=-1; }
    }
    // Under ConsoleLock. A forgotten console shows up again when it returns.
    bool Forgotten() const { return hiddenAt!=-2 && seenAt<=hiddenAt && !connections; }
    double RateAt(long long second) const { return rateSecond[second%RateSeconds]==second ? rate[second%RateSeconds] : 0; }
};
std::mutex ConsoleLock;  // Taken before SettingsLock when both are.
std::vector<Console*> Consoles;  // Never removed, so a Console* stays valid.
double Peak;             // The most sent to all consoles together in a second, under ConsoleLock.
long long RateSecond=-1; // The latest second counted, under ConsoleLock.

// Keep what we learned even when media sharing is off after a restart.
struct KnownConsole { std::string address; long long seen; std::string name; consoleid::Identity identity; };
std::vector<KnownConsole> Known;  // Under SettingsLock.

// The console at address, added the first time it shows up; NULL for this PC
// (the push's own connections), unless it was given with --xbox (the tests).
Console* ConsoleAt(DWORD address, bool* added=NULL) {
    if(added) *added=false;
    if(Loopback(address) && !FromXbox(address)) return NULL;
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t i=0;i<Consoles.size();++i) if(Consoles[i]->address==address) return Consoles[i];
    Consoles.push_back(new Console(address));
    {
        std::lock_guard<std::mutex> settings(SettingsLock);
        for(const auto& saved:Known) if(saved.address==Consoles.back()->text) {
            Consoles.back()->identity=saved.identity;
            break;
        }
    }
    if(added) *added=true;
    return Consoles.back();
}

// The console at address if it's known already; NULL if not.
Console* ConsoleIfKnown(DWORD address) {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t i=0;i<Consoles.size();++i) if(Consoles[i]->address==address) return Consoles[i];
    return NULL;
}

std::vector<Console*> AllConsoles() {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    return Consoles;
}

// Counts an FTP session of this server with a console while it's open (see
// Console::busy), so Aurora isn't restarted under it.
struct Busy {
    Console* c;
    explicit Busy(Console* console) : c(console) { if(c) ++c->busy; }
    ~Busy() { if(c) --c->busy; }
private:
    Busy(const Busy&); Busy& operator=(const Busy&);
};
// Held while talking to a console's Aurora FTP server, so a save backup and
// its push thread don't use it at once.
std::mutex& FtpLockFor(DWORD address) {
    static std::mutex lock;
    static std::map<DWORD,std::mutex*> locks;
    std::lock_guard<std::mutex> hold(lock);
    std::mutex*& m=locks[address];
    if(!m) m=new std::mutex;
    return *m;
}
void QueueSaves(DWORD address, const std::string& game);
bool CopyingTo(DWORD address);
void SyncSoon();
void FollowStep();
void FollowSoon(DWORD address);
void FollowAllSoon();
void SyncJson(::web::Json& j, const struct Options& o);
void ConflictsJson(::web::Json& j);
void RefreshWake(const Console& console, FtpClient& ftp, const Options& o);

// How a console gets each game, as its "Games on this console" on the
// dashboard says: folder, a game folder in xboxFolder (Hdd1:\NetISO), as
// always; god, a small Games on Demand package of the game's tile launcher
// (see GodTiles), which the Xbox's own menu lists as well as Aurora, with
// the game folder it starts from kept where Aurora doesn't look; none, not on
// that console. A console's mode ("": the default, Options' tileMode) goes
// for its games but those it names (by their listed name, lower case).
const char TileFolder[]="folder", TileGod[]="god", TileNone[]="none";
bool IsTileMode(const std::string& mode) { return mode==TileFolder || mode==TileGod || mode==TileNone; }
struct TileChoice { std::string mode; std::map<std::string,std::string> games; };
std::map<std::string,TileChoice> TileChoices;  // By the console's address, under SettingsLock.
// What a console gets of a game (its listed name), under SettingsLock.
std::string TileModeOf(const Options& o, const TileChoice* choice, const std::string& name) {
    if(choice) {
        std::map<std::string,std::string>::const_iterator game=choice->games.find(Lower(name));
        if(game!=choice->games.end()) return game->second;
        if(!choice->mode.empty()) return choice->mode;
    }
    return IsTileMode(o.tileMode) ? o.tileMode : std::string(TileFolder);
}
// This computer's addresses as far back as the settings file remembers
// (own_addresses), newest last, so a NetISO.xex.txt naming an address it had
// is told from one naming another server (see FollowAddress). Under SettingsLock.
std::vector<std::string> OwnAddresses;
const size_t OwnAddressesKept = 16;
// The LAN party (see party.h), kept in the settings file; under PartyLock,
// which no other lock is taken under.
Party TheParty;
std::mutex PartyLock;
// Held while the party is changed (ChangeParty, PartyRaffle, KeepTeams,
// ChangeSeats, LoadConfig), from reading it to saving it, so changes sent
// at once (each request has its own thread) don't undo each other. Taken
// before any other lock.
std::mutex PartyChangeLock;
Party CurrentParty() { std::lock_guard<std::mutex> hold(PartyLock); return TheParty; }
// The saved parties (party.h), newest first; under PartyLock too.
std::vector<PartyPreset> PartyPresets;
std::vector<PartyPreset> PartyPresetsNow() { std::lock_guard<std::mutex> hold(PartyLock); return PartyPresets; }
// The LAN party's guest profiles (see guests.h), kept in the settings file;
// under GuestLock, which no other lock is taken under.
std::vector<GuestProfile> GuestProfiles;
std::mutex GuestLock;
std::vector<GuestProfile> GuestProfilesNow() { std::lock_guard<std::mutex> hold(GuestLock); return GuestProfiles; }
// The users (see users.h), kept in users.ini beside the settings file, also
// under GuestLock. UsersSaved: each one's line (UserContent) as users.ini
// last had it, by id, so a user whose line changes gets a new "changed";
// UsersWritten: the file's text as last written or read.
std::vector<User> Users;
std::map<std::string,std::string> UsersSaved;
std::string UsersWritten;
// The user called name, made if there's none (under GuestLock).
User& UserFor(const std::string& name) {
    User* u=UserNamed(Users,name);
    if(u) return *u;
    User fresh;
    fresh.id=NewUserId(); fresh.name=name; fresh.changed=(long long)time(NULL);
    Users.push_back(fresh);
    return Users.back();
}
std::string UserIdOf(const std::string& name) { std::lock_guard<std::mutex> hold(GuestLock); User* u=UserNamed(Users,name); return u ? u->id : std::string(); }
// The seated guests' profiles going to their consoles after a spin or a
// swap (PushSeatProfiles), by console address: what NetDiscParty.xex and
// the page show meanwhile. Under GuestLock.
struct SeatProfiles {
    std::string state;   // "copying", "ready" or "failed".
    int done, total;     // Guests whose profile is on it, of those seated there who have one.
    std::string now;     // The guest whose profile is being copied.
    std::string note;    // Who has no profile yet, or what went wrong.
    SeatProfiles() : done(0), total(0) {}
};
std::map<std::string,SeatProfiles> SeatPushes;
void PushSeatProfilesSoon();
void AdoptGuestProfile(const std::string& name, unsigned long long xuid, const std::string& gamertag, const std::string& console);
void PlaysOn(const std::string& name, unsigned long long xuid, const std::string& console);
std::string PartyAppJobAnswer(const std::string& console, int index, const std::string& body);
std::string PartyAppJobFor(const std::string& console);
std::vector<std::string> GuestsWithoutProfile();
// Each name on the guest list gets its profile by itself (MakeProfilesSoon),
// seconds after the list last changed.
enum { AutoMakeDelaySeconds = 8 };
void MakeProfilesSoon(double seconds);
// What each guest did at the parties (see GuestStats in party.h): kept in
// the settings file with the guest list, by name; under StatsLock, which no
// other lock is taken under.
std::vector<GuestStats> GuestStatsList;
std::mutex StatsLock;
std::atomic<bool> StatsReading(false);  // POST /api/party/stats reads them now.
std::vector<GuestStats> GuestStatsNow() { std::lock_guard<std::mutex> hold(StatsLock); return GuestStatsList; }
GuestStats& StatsOf(const std::string& name) {  // Under StatsLock.
    for(size_t i=0;i<GuestStatsList.size();++i) if(SameName(GuestStatsList[i].name,name)) return GuestStatsList[i];
    GuestStats g; g.name=name;
    GuestStatsList.push_back(g);
    return GuestStatsList.back();
}
// The guests playing on a console now (or who played on it last): those who
// signed in on its party screen, else those seated there; none when no party is on.
std::vector<std::string> GuestsAt(const std::string& address);
// A game on console ended after seconds: the time goes to its guests'.
void GuestsPlayed(const std::string& address, double seconds, const std::string& game);
// The gamerscore of the guests at a console, read again from their profiles
// there a little after it's back in Aurora (ReadGuestStats).
void GuestStatsSoon(const std::string& address, double seconds);
// The party's version, one more with each change (Save), which
// NetDiscParty.xex waits on (PartyWait) so it hears of a spin at once
// without asking again and again.
std::mutex PartyNewsLock;
std::condition_variable PartyNewsCome;
unsigned long long PartyVersion=1;
// The live feed on the big screen (Marcus 2026-11-02): what happens at the
// party as it happens, newest last; FeedMost kept, while a party is on.
// Join from a phone: how posting the party to its relay went (RelayLoop).
struct RelayState { bool ok; std::string error; double at; int joins; RelayState() : ok(false), at(0), joins(0) {} };
RelayState RelayNow;
std::mutex RelayLock;
// A party code: 6 letters and digits, none that look alike (no I, O, 0, 1).
std::string NewPartyCode() {
    static const char letters[]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    const std::string random=web::NewSecret();
    std::string code;
    for(int i=0;i<6;++i) code+=letters[strtoul(random.substr(size_t(i)*2,2).c_str(),NULL,16)%32];
    return code;
}
struct FeedItem { long long at; std::string kind, text; };
std::deque<FeedItem> Feed;
std::mutex FeedLock;
enum { FeedMost = 30, FeedShown = 12 };
// When anything was last done for the party (a join, a sign-in, a spin, a
// game started or won), for Turn off all when idle; Now() seconds.
std::atomic<long long> PartyActiveAt(0);
// How often the live feed asks each party console's Aurora for its signed-in
// profiles' gamerscore (LiveLoop).
double LiveEverySeconds = 40;
void PartyBusy() { PartyActiveAt=(long long)Now(); }
void PartyNews();
Party CurrentParty();
void PartyFeed(const char* kind, const char* format, ...) {
    if(!CurrentParty().active) return;
    char text[400];
    va_list a; va_start(a,format); _vsnprintf_s(text,sizeof(text),_TRUNCATE,format,a); va_end(a);
    {
        std::lock_guard<std::mutex> hold(FeedLock);
        FeedItem item={(long long)time(NULL),kind,text};
        Feed.push_back(item);
        while(Feed.size()>FeedMost) Feed.pop_front();
    }
    PartyBusy();
    PartyNews();
}
void PartyNews() {
    { std::lock_guard<std::mutex> hold(PartyNewsLock); ++PartyVersion; }
    PartyNewsCome.notify_all();
}
// The version once it isn't seen any more, or after ms.
unsigned long long WaitForParty(unsigned long long seen, int ms) {
    std::unique_lock<std::mutex> hold(PartyNewsLock);
    PartyNewsCome.wait_for(hold,std::chrono::milliseconds(ms),[seen]() { return PartyVersion!=seen; });
    return PartyVersion;
}
// Who signed in on NetDiscParty.xex (PartySignIn): on each console (by its
// address), the guest of a seat there, the controller (0-3) and the Xbox
// profile. Only those still in a seat on that console count (SignedIn), so
// a new draw or a swap needs no clearing. Under PartyLock.
struct PartySignInRecord { std::string name, gamertag; int controller; unsigned long long xuid; };
std::map<std::string,std::vector<PartySignInRecord> > SignIns;
// What counts of it now: for each seat on the console address, its record (NULL: not signed in).
std::vector<const PartySignInRecord*> SignedIn(const Party& p, const std::string& address) {
    std::vector<const PartySignInRecord*> out;
    for(size_t i=0;i<p.seats.size();++i) if(p.seats[i].first==address) {
        const std::vector<PartySignInRecord>& had=SignIns[address];
        for(size_t k=0;k<p.seats[i].second.size();++k) {
            const PartySignInRecord* found=NULL;
            for(size_t r=0;r<had.size() && !found;++r) if(SameName(had[r].name,p.seats[i].second[k])) found=&had[r];
            out.push_back(found);
        }
    }
    return out;
}
// The consoles whose NetDiscParty.xex waited on the server lately (PartyWait),
// with when (Now()): those show the wheel, so don't need it opened.
std::mutex WheelSeenLock;
std::map<std::string,double> WheelSeen;
const double WheelSeenSeconds = 40;
// The consoles OpenWheel had Aurora start the wheel on, with when: Aurora is
// closing there for a moment, so its FTP server is left alone.
std::map<std::string,double> WheelOpened;  // Under WheelSeenLock.
bool WheelOpening(const std::string& address, double seconds) {
    std::lock_guard<std::mutex> hold(WheelSeenLock);
    std::map<std::string,double>::const_iterator at=WheelOpened.find(address);
    return at!=WheelOpened.end() && Now()-at->second<seconds;
}
bool ShowsWheel(const std::string& address) {
    std::lock_guard<std::mutex> hold(WheelSeenLock);
    std::map<std::string,double>::const_iterator at=WheelSeen.find(address);
    return at!=WheelSeen.end() && Now()-at->second<WheelSeenSeconds;
}
// Which build of NetDiscParty.xex each console runs (its NETDISC_BUILD_STAMP,
// sent with PartyWait; 0 from one older than that), and the build each was
// last told to make way for this server's (WheelUpdate). Under WheelSeenLock.
std::map<std::string,unsigned> WheelBuild, WheelUpdateAsked;
bool WheelAppBuiltIn=false;  // This server carries the wheel app of its own build (not Docker's download).
// Whether the app on a console is older than the one this server would put
// there, and it hasn't been told so for that build yet: it then goes back to
// Aurora by itself (asking PartyEdit "reopen"), and OpenWheel puts the new one there.
bool WheelUpdate(const std::string& address) {
    if(!WheelAppBuiltIn || !NETDISC_BUILD_STAMP) return false;
    std::lock_guard<std::mutex> hold(WheelSeenLock);
    std::map<std::string,unsigned>::const_iterator b=WheelBuild.find(address), a=WheelUpdateAsked.find(address);
    return b!=WheelBuild.end() && b->second && b->second<NETDISC_BUILD_STAMP && (a==WheelUpdateAsked.end() || a->second!=b->second);
}
// The guests who joined on a console's party screen (PartyEdit "join"), by
// their name in lower case: the console's address. Under PartyLock.
std::map<std::string,std::string> JoinedOn;
std::string PartyText(unsigned long long version, const std::string& address);
void VoteJson(web::Json& j);
std::string PartyEdit(const std::string& peer, const std::string& text, std::string& said);
bool ChangeParty(const web::Value& v, std::string& error);
// The consoles to open the wheel on, for a spin or "open on all" from
// console from: the party's (all: every console that answers), not from,
// not showing it already, and in Aurora (not in a game).
std::vector<Console*> WheelToOpen(const std::string& from, bool all);
// Opens the wheel on each of them, on threads of their own (OpenWheel).
void OpenWheels(const std::vector<Console*>& consoles);
bool OpenPartyEverywhere(const std::string& from, int& opened, std::string& error);
// How long the wheel waits before it turns when it was opened on the
// consoles first: Aurora closes, the app starts and finds the server.
enum { OpenLeadMs = 12000 };
bool StartSpin(bool pick, int teams, const std::string& title, int seed, const std::vector<std::string>* consoles, int leadMs,
               Spin& out, std::string& note, std::string& error, const std::vector<std::pair<std::string,int> >* among = NULL);

// A line about one console: "Xbox 192.168.1.30: ...".
void XboxLog(const Console& console, const char* format, ...) {
    char text[2048];
    va_list a; va_start(a,format); _vsnprintf_s(text,sizeof(text),_TRUNCATE,format,a); va_end(a);
    Log("Xbox %s: %s",console.text,text);
}

const size_t ConsoleEventKeep = 5;
// An event about one console: in the activity list as "text on <address>"
// (or as global, if given), and as text under the console's own card.
void XboxEvent(const Console& console, int kind, const std::string& text, const std::string& global = std::string()) {
    Event(kind,"%s",(global.empty() ? text+" on "+console.text : global).c_str());
    Happening h = {0, (long long)time(NULL), kind, text};
    std::lock_guard<std::mutex> hold(ConsoleLock);
    console.recent.push_back(h);
    if(console.recent.size()>ConsoleEventKeep) console.recent.pop_front();
}

// Play history ----------------------------------------------------------------
//
// How often and how long each game was played, by its listed name (without
// .iso, in lower case), kept in plays.ini next to the settings file (in
// memory only without one): a game counts from its mount until the console
// is back in Aurora, goes offline, or mounts another game. A mount of
// another disc of the same game (a disc swap) goes on with it.

struct Played { int times; double seconds; long long last; };
std::mutex PlaysLock;
std::map<std::string,Played> Plays;  // Under PlaysLock.

std::string PlaysPath(const std::string& configPath) {
    std::string map=DiscMapPath(configPath);
    return map.empty() ? std::string() : map.substr(0,map.size()-9)+"plays.ini";
}
std::string UsersPath(const std::string& configPath) {
    std::string map=DiscMapPath(configPath);
    return map.empty() ? std::string() : map.substr(0,map.size()-9)+"users.ini";
}

// The users brought up to date with what they're kept from (under GuestLock;
// stats read before, as StatsLock isn't taken under it): every guest on the
// party's list and every profile made is a user, and each user's profile
// and stats are the records' (GuestProfiles, GuestStatsList). A user whose
// line changed gets "changed" now.
void RefreshUsers(const Party& party, const std::vector<GuestStats>& stats) {
    long long now=(long long)time(NULL);
    for(size_t i=0;i<party.guests.size();++i) UserFor(party.guests[i].name);
    for(size_t i=0;i<GuestProfiles.size();++i) if(!GuestProfiles[i].xuid.empty()) UserFor(GuestProfiles[i].name);
    for(size_t i=0;i<Users.size();++i) {
        User& u=Users[i];
        if(u.removed) continue;
        GuestProfile* p=GuestProfileNamed(GuestProfiles,u.name);
        if(p && !p->xuid.empty()) { u.gamertag=p->gamertag; u.xuid=p->xuid; u.made=p->made; u.adopted=p->adopted; }
        else { u.gamertag.clear(); u.xuid.clear(); u.made=0; u.adopted=false; }
        for(size_t k=0;k<stats.size();++k) {
            if(!SameName(stats[k].name,u.name)) continue;
            const GuestStats& g=stats[k];
            u.gamerscore=g.gamerscore; u.achievements=g.achievements; u.readAt=g.readAt; u.playSeconds=g.playSeconds;
            u.plays=g.plays; u.parties=g.parties; u.lastParty=g.lastParty; u.lastGame=g.lastGame;
            break;
        }
        std::string content=UserContent(u);
        std::string& saved=UsersSaved[u.id];
        if(saved!=content) { u.changed=std::max(now,u.changed+1); saved=content; }
    }
}
// A user's profile into the records (under GuestLock): the record of the
// same XUID takes the user's name (renamed on another computer), and the
// record named takes the profile. Which consoles have it is this computer's.
void UserIntoRecords(const User& u) {
    if(u.xuid.empty()) return;  // Not made yet: the record (if any) says what's planned.
    for(size_t i=0;i<GuestProfiles.size();++i)
        if(GuestProfiles[i].xuid==u.xuid && !SameName(GuestProfiles[i].name,u.name) && !GuestProfileNamed(GuestProfiles,u.name)) GuestProfiles[i].name=u.name;
    GuestProfile* p=GuestProfileNamed(GuestProfiles,u.name);
    if(!p) { GuestProfile fresh; fresh.name=u.name; GuestProfiles.push_back(fresh); p=&GuestProfiles.back(); }
    if(p->xuid!=u.xuid) { p->on.clear(); p->stale.clear(); p->playedOn.clear(); p->madeOn.clear(); }
    p->gamertag=u.gamertag; p->xuid=u.xuid; p->made=u.made; p->adopted=u.adopted;
}
// A user's stats into GuestStatsList (under StatsLock).
GuestStats& StatsOf(const std::string& name);
void UserIntoStats(const User& u) {
    if(u.gamerscore<0 && u.achievements<0 && !u.readAt && !u.playSeconds && !u.plays && !u.parties && !u.lastParty && u.lastGame.empty()) return;
    GuestStats& g=StatsOf(u.name);
    g.gamerscore=u.gamerscore; g.achievements=u.achievements; g.readAt=u.readAt; g.playSeconds=u.playSeconds;
    g.plays=u.plays; g.parties=u.parties; g.lastParty=u.lastParty; g.lastGame=u.lastGame;
}
// users.ini into the records (LoadConfig); the first time there's none, the
// users are made from the party's guest list and the records at the next Save.
void LoadUsers(const std::string& configPath) {
    std::string path=UsersPath(configPath), text;
    std::vector<User> users;
    bool had=!path.empty() && config::ReadFile(path,text,16<<20);
    if(had) ReadUsers(text,users);
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        Users=users;
        UsersSaved.clear();
        UsersWritten=had ? text : std::string();
        for(size_t i=0;i<Users.size();++i) {
            UsersSaved[Users[i].id]=UserContent(Users[i]);
            if(!Users[i].removed) UserIntoRecords(Users[i]);
        }
    }
    std::lock_guard<std::mutex> hold(StatsLock);
    for(size_t i=0;i<users.size();++i) if(!users[i].removed) UserIntoStats(users[i]);
}
// users.ini written (Save), if it changed.
void SaveUsers(const std::string& configPath, const Party& party) {
    std::vector<GuestStats> stats=GuestStatsNow();
    std::string path=UsersPath(configPath), text;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        RefreshUsers(party,stats);
        text=UsersText(Users);
        if(path.empty() || text==UsersWritten) return;
        UsersWritten=text;
    }
    if(!config::WriteFile(path,text,false)) Log("Couldn't save the users in %s.",config::FromUtf8(path).c_str());
}

// plays.ini: a line "times|seconds|last|name" for each game (last: time()).
void ReadPlays(const std::string& text, std::map<std::string,Played>& plays) {
    for(size_t at=0;at<text.size();) {
        size_t end=text.find('\n',at);
        std::string line=text.substr(at,end==std::string::npos ? std::string::npos : end-at);
        at=end==std::string::npos ? text.size() : end+1;
        if(!line.empty() && line[line.size()-1]=='\r') line.erase(line.size()-1);
        Played p={0,0,0};
        int name=0;
        if(sscanf(line.c_str(),"%d|%lf|%lld|%n",&p.times,&p.seconds,&p.last,&name)<3 || !name || !line[name]) continue;
        plays[line.substr(size_t(name))]=p;
    }
}

void LoadPlays(const std::string& configPath) {
    std::string path=PlaysPath(configPath), text;
    if(path.empty() || !config::ReadFile(path,text,16<<20)) return;
    std::lock_guard<std::mutex> hold(PlaysLock);
    ReadPlays(text,Plays);
}

// The play history of this computer's other devices in the sync (their
// plays.ini, kept in Sync\devices\<id>\), added up: the dashboard counts
// it with this computer's own. Under PlaysLock.
std::map<std::string,Played> OtherPlays;

void SavePlays() {
    std::string path=PlaysPath(Current().configPath), text;
    if(path.empty()) return;
    {
        std::lock_guard<std::mutex> hold(PlaysLock);
        for(std::map<std::string,Played>::const_iterator p=Plays.begin();p!=Plays.end();++p) {
            char line[64]; _snprintf_s(line,sizeof(line),_TRUNCATE,"%d|%.0f|%lld|",p->second.times,p->second.seconds,p->second.last);
            text+=line+p->first+"\n";
        }
    }
    if(!config::WriteFile(path,text,false)) Log("Couldn't save the play history to %s.",config::FromUtf8(path).c_str());
}

// Has the dashboard read the games again: what a console has of them (its
// tiles, its installed games, its title updates) changed, or which consoles
// their title updates are compared on.
void GamesChanged() {
    std::lock_guard<std::mutex> hold(GamesListLock);
    ++GamesVersion;
}

// Saves the play history, and has the dashboard read the games again.
void PlaysChanged() {
    SavePlays();
    GamesChanged();
}

// Last played (Marcus 2026-11-04: "resume where you left off") -----------------
//
// Each profile's latest game on each console, for the console page's Last
// played card and its Play again button. Who played is who was signed in
// (as the console's Aurora says; its web server answers in a game too)
// LastPlayLookSeconds after a game started, from a disc NetISO serves
// (PlayStarted) or a copy installed on the console started from the
// dashboard (StartOn), looked at once more after LastPlayAgainSeconds if
// nobody was signed in yet. Any profile counts, a user's or not. Kept in
// lastplayed.ini beside plays.ini: one line per console and profile, the
// newest LastPlaysKept.
struct LastPlay {
    std::string address, xuid, gamertag;  // XUID: 16 hex digits, upper case.
    std::string game;                     // Its listed name (UTF-8, without .iso).
    DWORD titleId;
    long long at;       // When it started (Unix seconds).
    long long seconds;  // How long it was played: 0 while it runs, or for a copy the end of isn't seen.
};
const size_t LastPlaysKept = 200;
const double LastPlayLookSeconds = 20;   // A game quit sooner didn't really start.
const double LastPlayAgainSeconds = 90;
std::mutex LastPlaysLock;
std::vector<LastPlay> LastPlays;  // Under LastPlaysLock, newest first.

std::string LastPlaysPath(const std::string& configPath) {
    std::string map=DiscMapPath(configPath);
    return map.empty() ? std::string() : map.substr(0,map.size()-9)+"lastplayed.ini";
}
// A gamertag in a line of lastplayed.ini: % and | as %25 and %7C.
std::string LastPlayField(const std::string& text) {
    std::string out;
    for(size_t i=0;i<text.size();++i) {
        if(text[i]=='%') out+="%25";
        else if(text[i]=='|') out+="%7C";
        else if(text[i]=='\r' || text[i]=='\n') out+=' ';
        else out+=text[i];
    }
    return out;
}
std::string LastPlayUnfield(const std::string& text) {
    std::string out;
    for(size_t i=0;i<text.size();++i) {
        if(text.compare(i,3,"%25")==0) { out+='%'; i+=2; }
        else if(text.compare(i,3,"%7C")==0 || text.compare(i,3,"%7c")==0) { out+='|'; i+=2; }
        else out+=text[i];
    }
    return out;
}
// A profile's XUID as Aurora gives it, as 16 upper case hex digits; false for none.
bool XuidOf(const std::string& text, std::string& xuid) {
    std::string t=text;
    if(t.size()>2 && t[0]=='0' && (t[1]=='x' || t[1]=='X')) t=t.substr(2);
    if(t.empty() || t.size()>16) return false;
    for(size_t i=0;i<t.size();++i) if(!isxdigit((unsigned char)t[i])) return false;
    xuid=std::string(16-t.size(),'0')+t;
    for(size_t i=0;i<16;++i) xuid[i]=char(toupper((unsigned char)xuid[i]));
    return xuid!="0000000000000000";
}

// lastplayed.ini: "at|seconds|titleid|address|xuid|gamertag|game" (game last, as it is).
void LoadLastPlays(const std::string& configPath) {
    std::string path=LastPlaysPath(configPath), text;
    std::vector<LastPlay> list;
    if(!path.empty() && config::ReadFile(path,text,4<<20))
        for(size_t at=0;at<text.size();) {
            size_t end=text.find('\n',at);
            std::string line=text.substr(at,end==std::string::npos ? std::string::npos : end-at);
            at=end==std::string::npos ? text.size() : end+1;
            if(!line.empty() && line[line.size()-1]=='\r') line.erase(line.size()-1);
            std::vector<std::string> f;
            size_t from=0;
            for(int k=0;k<6;++k) {
                size_t bar=line.find('|',from);
                if(bar==std::string::npos) break;
                f.push_back(line.substr(from,bar-from));
                from=bar+1;
            }
            if(f.size()<6 || from>=line.size()) continue;
            LastPlay p;
            p.at=atoll(f[0].c_str()); p.seconds=atoll(f[1].c_str()); p.titleId=(DWORD)strtoul(f[2].c_str(),NULL,16);
            p.address=f[3]; p.gamertag=LastPlayUnfield(f[5]); p.game=line.substr(from);
            if(p.at<=0 || inet_addr(p.address.c_str())==INADDR_NONE || !XuidOf(f[4],p.xuid)) continue;
            list.push_back(p);
        }
    std::sort(list.begin(),list.end(),[](const LastPlay& a, const LastPlay& b) { return a.at>b.at; });
    if(list.size()>LastPlaysKept) list.resize(LastPlaysKept);
    std::lock_guard<std::mutex> hold(LastPlaysLock);
    LastPlays=list;
}
void SaveLastPlays() {
    std::string path=LastPlaysPath(Current().configPath), text;
    if(path.empty()) return;
    {
        std::lock_guard<std::mutex> hold(LastPlaysLock);
        for(size_t i=0;i<LastPlays.size();++i) {
            const LastPlay& p=LastPlays[i];
            char head[64]; _snprintf_s(head,sizeof(head),_TRUNCATE,"%lld|%lld|%08X|",p.at,p.seconds,p.titleId);
            text+=head+p.address+"|"+p.xuid+"|"+LastPlayField(p.gamertag)+"|"+p.game+"\n";
        }
    }
    if(!config::WriteFile(path,text,false)) Log("Couldn't save who played last in %s.",config::FromUtf8(path).c_str());
}

// The Unix time of a Now() moment.
long long UnixAt(double now) { return (long long)time(NULL)-(long long)(Now()-now+0.5); }

// The profiles signed in on the console, as its Aurora says (XUID, gamertag); false if it didn't answer.
bool SignedInProfiles(DWORD address, const Options& o, std::vector<std::pair<std::string,std::string> >& out) {
    AuroraWeb aurora(address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,5);
    std::string body;
    web::Value v;
    if(!aurora.Get("/profile","/getProfileInfo",body) || !web::Parse(body,v) || v.type!=web::Value::Array) return false;
    for(size_t i=0;i<v.items.size();++i) {
        const web::Value* x=v.items[i].Get("xuid");
        const web::Value* tag=v.items[i].Get("gamertag");
        const web::Value* in=v.items[i].Get("signedin");
        std::string xuid;
        if(!x || x->type!=web::Value::String || !XuidOf(x->text,xuid)) continue;
        if(in && in->type==web::Value::Number && in->number==0) continue;
        std::string gamertag=tag && tag->type==web::Value::String ? tag->text : std::string();
        bool again=false;
        for(size_t k=0;k<out.size() && !again;++k) again=out[k].first==xuid;
        if(!again) out.push_back(std::make_pair(xuid,gamertag));
    }
    return true;
}

// The profiles played game on the console at address, from at (Unix seconds).
void LastPlayed(const std::string& address, const std::vector<std::pair<std::string,std::string> >& profiles, const std::string& game, DWORD titleId, long long at) {
    if(profiles.empty()) return;
    {
        std::lock_guard<std::mutex> hold(LastPlaysLock);
        for(size_t i=0;i<profiles.size();++i) {
            for(size_t k=LastPlays.size();k-->0;)
                if(LastPlays[k].address==address && LastPlays[k].xuid==profiles[i].first) LastPlays.erase(LastPlays.begin()+k);
            LastPlay p;
            p.address=address; p.xuid=profiles[i].first; p.gamertag=profiles[i].second; p.game=game; p.titleId=titleId; p.at=at; p.seconds=0;
            LastPlays.insert(LastPlays.begin(),p);
        }
        std::stable_sort(LastPlays.begin(),LastPlays.end(),[](const LastPlay& a, const LastPlay& b) { return a.at>b.at; });
        if(LastPlays.size()>LastPlaysKept) LastPlays.resize(LastPlaysKept);
    }
    SaveLastPlays();
}
// The game the console at address started at (Unix seconds) ended after seconds.
void LastPlayEnded(const std::string& address, long long at, double seconds) {
    bool changed=false;
    {
        std::lock_guard<std::mutex> hold(LastPlaysLock);
        for(size_t i=0;i<LastPlays.size();++i) {
            LastPlay& p=LastPlays[i];
            if(p.address!=address || p.at<at-3 || p.at>at+3) continue;
            p.seconds=std::max(1LL,(long long)(seconds+0.5));
            changed=true;
        }
    }
    if(changed) SaveLastPlays();
}

// Who plays the game console started: since (its gameSince) for a disc
// NetISO serves, or launched (its launchedAt) for a copy installed on it.
// Looked at in the background, while it still plays that game.
void FollowPlayers(Console& console, const std::string& game, DWORD titleId, double since, long long launched) {
    DWORD address=console.address;
    std::string text=console.text;
    long long at=launched ? UnixAt(launched/1000.0) : UnixAt(since);
    std::thread([=]() {
        Console* c=ConsoleIfKnown(address);
        if(!c) return;
        const double looks[]={ LastPlayLookSeconds, LastPlayAgainSeconds };
        double start=launched ? launched/1000.0 : since;
        for(size_t i=0;i<sizeof(looks)/sizeof(looks[0]);++i) {
            double wait=start+looks[i]-Now();
            if(wait>0) std::this_thread::sleep_for(std::chrono::milliseconds((long long)(wait*1000)));
            bool still;
            if(launched) still=c->launchedAt==launched;
            else { std::lock_guard<std::mutex> hold(ConsoleLock); still=c->game==game && c->gameSince==since; }
            if(!still) return;
            if(launched && !c->launchLeft) continue;  // Not seen leaving Aurora yet.
            std::vector<std::pair<std::string,std::string> > profiles;
            if(!SignedInProfiles(address,Current(),profiles) || profiles.empty()) continue;
            LastPlayed(text,profiles,game,titleId,at);
            std::string names;
            for(size_t k=0;k<profiles.size();++k) names+=(k ? ", " : "")+(profiles[k].second.empty() ? profiles[k].first : profiles[k].second);
            XboxLog(*c,"%s plays %s (for Last played on its page).",names.c_str(),game.c_str());
            return;
        }
    }).detach();
}

// Ends the game console plays, adding its time; true if there was one.
bool PlayEnded(Console& console) {
    std::string game;
    double since;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        game.swap(console.game);
        since=console.gameSince;
        console.gameTitle=0;
    }
    if(game.empty()) return false;
    {
        std::lock_guard<std::mutex> hold(PlaysLock);
        Plays[Lower(game)].seconds+=std::max(0.0,Now()-since);
    }
    PlaysChanged();
    LastPlayEnded(console.text,UnixAt(since),Now()-since);
    GuestsPlayed(console.text,std::max(0.0,Now()-since),game);
    return true;
}

// console mounted game (its listed name), or started it again from the disc.
// The guests signed in on this console's party screen play there now: their
// copies on the other consoles fall behind (PlaysOn).
void PlayersPlayOn(const std::string& address) {
    Party p=CurrentParty();
    std::vector<PartySignInRecord> here;
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        std::vector<const PartySignInRecord*> in=SignedIn(p,address);
        for(size_t i=0;i<in.size();++i) if(in[i]) here.push_back(*in[i]);
    }
    for(size_t i=0;i<here.size();++i) PlaysOn(here[i].name,here[i].xuid,address);
}
void PlayStarted(Console& console, const std::string& name, DWORD titleId) {
    std::string game=config::ToUtf8(WithoutIso(name));
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(!console.game.empty() && titleId && console.gameTitle==titleId) return;  // Its other disc.
    }
    PlayEnded(console);
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        console.game=game; console.gameTitle=titleId; console.gameSince=Now();
    }
    console.gameEndedAt=0;
    double since;
    { std::lock_guard<std::mutex> hold(ConsoleLock); since=console.gameSince; }
    FollowPlayers(console,game,titleId,since,0);
    PlayersPlayOn(console.text);
    {
        std::lock_guard<std::mutex> hold(PlaysLock);
        Played& p=Plays[Lower(game)];
        ++p.times;
        p.last=(long long)time(NULL);
    }
    PlaysChanged();
}

// Turns a console off (through its debug monitor, xbdm) autoOffMinutes after
// its latest game ended, if it's still in Aurora and on then. Once a game.
void AutoOff(Console& c, const Options& o) {
    long long ended=c.gameEndedAt;
    if(!o.autoOffMinutes || !ended || Now()*1000-ended<o.autoOffMinutes*60000.0) return;
    if(c.busy>0) return;  // Not while this server works on it over FTP: once that's done.
    c.gameEndedAt=0;
    if(!c.inAurora || c.offline) return;
    DWORD address=c.address;
    int minutes=o.autoOffMinutes, port=o.xbdmPort;
    std::thread([address,minutes,port]() {
        Console* console=ConsoleIfKnown(address);
        std::string error;
        if(!console) return;
        if(Xbdm(address,port,"shutdown",error)) {
            XboxLog(*console,"turned off, %s after its last game.",Count(minutes,"minute","minutes").c_str());
            XboxEvent(*console,EventXbox,"Turned off after its last game");
        } else XboxLog(*console,"couldn't be turned off after its last game: %s.",error.c_str());
    }).detach();
}

// A game started from the dashboard that NetISO doesn't serve (a copy
// installed on the console) shows nothing here while it runs, so its end is
// told by Aurora's FTP server: tried (without logging in) FirstProbeSeconds
// after the start, then every GameProbeSeconds, it stops answering once the
// game runs, and answers again back in Aurora. Then what's installed on the
// console and its title updates are looked at again (Console::recheck), and
// the game's saves are backed up as after a game NetISO served. A start
// whose game never seemed to run (one quit within GameProbeSeconds, or one
// that didn't start) counts as back after LaunchGiveUpSeconds.
const double LaunchGiveUpSeconds = 120;
void FollowLaunch(Console& c, int port) {
    c.probeAt=(long long)((Now()+GameProbeSeconds)*1000);
    FtpClient ftp(c.address,port,"","",3);
    if(!ftp.Greets()) { c.launchLeft=true; return; }
    long long started=c.launchedAt;
    if(!started || (!c.launchLeft && Now()*1000-started<LaunchGiveUpSeconds*1000)) return;
    // Its saves are queued before it counts as back, so the follow waits for
    // that backup (see FollowStep).
    if(c.launchLeft) {
        std::string game;
        { std::lock_guard<std::mutex> hold(ConsoleLock); game=c.launchedGame; }
        QueueSaves(c.address,game);
    }
    c.launchedAt=0;
    c.ftp=2;
    c.recheck=true;
    if(c.launchLeft) {
        XboxLog(c,"back in Aurora after the game started from the dashboard (its FTP server answers).");
        LastPlayEnded(c.text,UnixAt(started/1000.0),Now()-started/1000.0);
        FollowSoon(c.address);
    }
}

// Tells when a console in a game is back in Aurora: its FTP port is tried
// (without logging in) FirstProbeSeconds after the mount and then every
// GameProbeSeconds, only while it's in a game, and answering means Aurora
// runs again. A game started from the disc in Aurora shows by its reads;
// one started from the dashboard, by FollowLaunch.
// The live feed's gamerscore (Marcus 2026-11-02: "Ola earned 20 G in Halo
// 3" on the big screen as it happens): every LiveEverySeconds, each party
// console's Aurora (its web server answers in a game too) says its
// signed-in profiles' gamerscore; a guest's that rose is news. And Turn off
// all when idle: the party's consoles turn off once none of them played or
// did anything for the party for its idleOffMinutes.
bool PowerOn(Console& console, const std::string& action, std::string& error);
void CloseVoteIfDue();
std::map<std::string,int> LiveScores;  // By XUID (upper case): the gamerscore seen last.
void LiveLook(Console& c, const Options& o, const std::string& game) {
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
    std::string body;
    web::Value v;
    if(!aurora.Get("/profile","/getProfileInfo",body) || !web::Parse(body,v) || v.type!=web::Value::Array) return;
    std::vector<GuestProfile> records=GuestProfilesNow();
    for(size_t i=0;i<v.items.size();++i) {
        const web::Value* x=v.items[i].Get("xuid");
        const web::Value* score=v.items[i].Get("gamerscore");
        const web::Value* in=v.items[i].Get("signedin");
        if(!x || x->type!=web::Value::String || !score || score->type!=web::Value::Number || (in && in->type==web::Value::Number && in->number==0)) continue;
        std::string xuid;
        if(!OfflineXuid(x->text,xuid)) continue;
        const GuestProfile* guest=NULL;
        for(size_t k=0;k<records.size() && !guest;++k) if(records[k].xuid==xuid) guest=&records[k];
        if(!guest) continue;
        int now=int(score->number), before=-1;
        {
            std::lock_guard<std::mutex> hold(StatsLock);
            std::map<std::string,int>::iterator seen=LiveScores.find(xuid);
            if(seen!=LiveScores.end()) before=seen->second;
            LiveScores[xuid]=now;
            GuestStats& g=StatsOf(guest->name);
            if(g.partyStart<0) g.partyStart=g.gamerscore>=0 ? g.gamerscore : now;
            if(before<0 && g.gamerscore>=0) before=g.gamerscore;
            g.gamerscore=std::max(g.gamerscore,now);
        }
        if(before>=0 && now>before) {
            if(game.empty()) PartyFeed("score","%s earned %d G",guest->name.c_str(),now-before);
            else PartyFeed("score","%s earned %d G in %s",guest->name.c_str(),now-before,game.c_str());
        }
    }
}
void LiveLoop() {
    double next=0;
    bool off=false;  // Turned off for this idle stretch already.
    for(;;Sleep(2000)) {
        Party p=CurrentParty();
        Options o=Current();
        std::vector<Console*> consoles;
        for(size_t i=0;i<p.consoles.size();++i) { Console* c=ConsoleIfKnown(inet_addr(p.consoles[i].c_str())); if(c) consoles.push_back(c); }
        bool playing=false;
        std::vector<Console*> on;
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            for(size_t i=0;i<consoles.size();++i) {
                Console& c=*consoles[i];
                if(c.offline || !(c.answers || c.connections>0)) continue;
                on.push_back(&c);
                if(!c.game.empty() || c.launchedAt) playing=true;
            }
        }
        if(playing) PartyBusy();
        CloseVoteIfDue();  // A game vote whose time is up closes (and the wheel spins).
        if(!p.active || Now()<next) {} else {
            next=Now()+LiveEverySeconds;
            for(size_t i=0;i<on.size();++i) {
                std::string game;
                { std::lock_guard<std::mutex> hold(ConsoleLock); game=on[i]->game; }
                LiveLook(*on[i],o,game);
            }
        }
        // Turn off all when idle.
        long long busyAt=PartyActiveAt.load();
        if(!busyAt) { PartyBusy(); continue; }
        bool idle=p.idleOffMinutes>0 && !on.empty() && Now()-double(busyAt)>=p.idleOffMinutes*60.0;
        if(!idle) { off=false; continue; }
        if(off) continue;
        off=true;
        Log("LAN party: no one played or did anything for the party for %s, so its consoles turn off (Turn off all when idle).",Count(p.idleOffMinutes,"minute","minutes").c_str());
        Event(EventInfo,"The party's consoles turned off after %s idle",Count(p.idleOffMinutes,"minute","minutes").c_str());
        for(size_t i=0;i<on.size();++i) {
            std::string error;
            if(!PowerOn(*on[i],"off",error)) XboxLog(*on[i],"didn't turn off when idle: %s",error.c_str());
        }
    }
}
void AuroraLoop() {
    for(;;) {
        Options o=Current();
        int port=o.ftpPort;
        std::vector<Console*> consoles=AllConsoles();
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            AutoOff(c,o);
            if(c.offline || Now()*1000<c.probeAt) continue;
            std::string game;
            { std::lock_guard<std::mutex> hold(ConsoleLock); game=WithoutIso(c.mounted); }
            // Not a NetISO game (its tile's disc mounts it, and that's told below).
            if(c.launchedAt && (c.connections<=0 || c.inAurora || game.empty())) { FollowLaunch(c,port); continue; }
            if(c.connections<=0 || c.inAurora || game.empty()) continue;
            c.probeAt=(long long)((Now()+GameProbeSeconds)*1000);
            FtpClient ftp(c.address,port,"","",3);
            if(!ftp.Greets()) continue;
            // Its saves are queued before it counts as in Aurora, so the
            // follow waits for that backup (see FollowStep).
            std::string mounted;
            { std::lock_guard<std::mutex> hold(ConsoleLock); mounted=c.mounted; }
            QueueSaves(c.address,mounted);
            c.sentInAurora=c.sent.load();
            c.inAurora=true;
            c.ftp=2;
            XboxLog(c,"back in Aurora after %s (its FTP server answers).",game.c_str());
            c.recheck=true;
            c.launchedAt=0;
            PlayEnded(c);
            GuestStatsSoon(c.text,20);
            c.gameEndedAt=(long long)(Now()*1000);
            XboxEvent(c,EventXbox,"Back in Aurora after "+game,std::string(c.text)+" is back in Aurora after "+game);
            FollowSoon(c.address);
        }
        Sleep(1000);
    }
}

// A ping, for PingLoop: a TCP connect to port at address, answered when it's
// accepted or refused (a reset, which comes only from a console that's on).
// The Xbox answers no ICMP ping (seen on the console), in Aurora or in a
// game. The round trip in ms, or -1 without an answer within timeoutMs.
int Knock(DWORD address, int port, int timeoutMs) {
    SOCKET s=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if(s==INVALID_SOCKET) return -1;
    u_long nonblocking=1;
    ioctlsocket(s,FIONBIO,&nonblocking);
    sockaddr_in to; memset(&to,0,sizeof(to)); to.sin_family=AF_INET; to.sin_addr.s_addr=address; to.sin_port=htons(u_short(port));
#ifdef _WIN32
    const int refused=WSAECONNREFUSED, refusedNow=WSAECONNREFUSED;
#else
    const int refused=ECONNREFUSED, refusedNow=20000+ECONNREFUSED;  // WSAGetLastError's code for it (posix_compat.h).
#endif
    double started=Now();
    int status=connect(s,reinterpret_cast<sockaddr*>(&to),sizeof(to)) ? WSAGetLastError() : 0;
    bool answered=!status || status==refusedNow;
    while(status==WSAEWOULDBLOCK && (Now()-started)*1000<timeoutMs) {
        fd_set writable,failed; FD_ZERO(&writable); FD_ZERO(&failed); FD_SET(s,&writable); FD_SET(s,&failed);
        timeval interval={0,100000};
        int rc=select(0,NULL,&writable,&failed,&interval);
        if(rc==SOCKET_ERROR) break;
        if(rc==0) continue;
        int error=0; int length=sizeof(error);
        if(getsockopt(s,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&error),&length)) break;
        answered=!error || error==refused;
        break;
    }
    if(answered && !status) shutdown(s,SD_SEND);
    closesocket(s);
    return answered ? int((Now()-started)*1000+0.5) : -1;
}

// The keepalive of a NetISO connection to a console that stopped answering
// pings (quick): a probe a second, so a connection to a console that is gone
// ends within seconds, and one whose network still answers stays. quick
// false puts back the usual timing.
void QuickKeepalive(SOCKET s, bool quick) {
#ifdef _WIN32
    tcp_keepalive k; k.onoff=1; k.keepalivetime=quick ? 1000 : 7200000; k.keepaliveinterval=1000;
    DWORD bytes;
    WSAIoctl(s,SIO_KEEPALIVE_VALS,&k,sizeof(k),NULL,0,&bytes,NULL,NULL);
#else
    int idle=quick ? 1 : 7200, interval=quick ? 1 : 75, count=quick ? 5 : 9;
    unsigned int timeout=quick ? 10000 : 0;  // Also for a reply it never acknowledged.
    setsockopt(s,IPPROTO_TCP,TCP_KEEPIDLE,&idle,sizeof(idle));
    setsockopt(s,IPPROTO_TCP,TCP_KEEPINTVL,&interval,sizeof(interval));
    setsockopt(s,IPPROTO_TCP,TCP_KEEPCNT,&count,sizeof(count));
    setsockopt(s,IPPROTO_TCP,TCP_USER_TIMEOUT,&timeout,sizeof(timeout));
#endif
}

void QuickKeepalives(Console& c, bool quick) {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(std::set<SOCKET>::const_iterator s=c.sockets.begin();s!=c.sockets.end();++s) QuickKeepalive(*s,quick);
}

// Its connections' keepalive back to the usual, once it shows it's on.
void NotSuspect(Console& c) {
    if(!c.suspectAt) return;
    c.suspectAt=0;
    QuickKeepalives(c,false);
}

void GoOffline(Console& c, long long now) {
    c.offlineAt=now;
    c.offline=true;
    c.launchedAt=0;  // Back online, it's looked at again (BackOnline).
    PlayEnded(c);
    c.gameEndedAt=0;
    XboxLog(c,"offline: the last %d pings got no answer%s.",OfflinePings,c.suspectAt ? ", and its NetISO connection ended" : "");
    c.suspectAt=0;
    XboxEvent(c,EventXbox,"Went offline",std::string(c.text)+" went offline");
}

void BackOnline(Console& c, const char* how) {
    c.offline=false;
    FollowSoon(c.address);
    c.missed=0;
    c.recheck=true;
    XboxLog(c,"back online (%s).",how);
    XboxEvent(c,EventXbox,"Back online",std::string(c.text)+" is back online");
}

// Pings each console (Knock, on Aurora's FTP port) every pingSeconds (--ping)
// to tell when one is switched off: a console that's off sends NetISO nothing, and its NetISO connection
// would only end after the system's TCP keepalive (two hours on Windows), so
// it showed as connected all that time. A console that sent NetISO a request
// within pingSeconds isn't pinged. One that answered pings before and then
// misses OfflinePings in a row is offline, once its NetISO connections end:
// they get a quick keepalive (QuickKeepalive), which ends them within seconds
// if the console is gone. A connection that outlasts it shows the console is
// on, though not answering pings. A console that never answered a ping is
// never offline.
// Each console's own name (see ConsoleName in aurora.h), read while it's on
// (it answers pings, uses NetISO or Aurora's FTP server answers): when it's
// not known yet, NameRetrySeconds after a try that failed, and every
// NameEverySeconds besides, so a name changed on the console shows.
const double NameEverySeconds = 600, NameRetrySeconds = 60;
bool LookName(Console& c, const Options& o) {
    std::string name, id, serial, error;
    c.nameAt=(long long)(Now()*1000);
    if(!ConsoleName(c.address,o.namePort,name,id,serial,error)) return false;
    if(!serial.empty()) serial=web::Sha256Hex("NetDisc360/serial/v1"+serial);
    std::string was;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        c.identity.Media(id,serial);
        if(name.empty()) return false;
        was=c.name; c.name=name;
    }
    if(was!=name) XboxLog(c,"its own name (Console Settings on it) is %s.",name.c_str());
    return true;
}
// Its name as the page shows it: its own, or as last read (kept in the
// settings file); "" if never read.
std::string NameOf(const Console& c) {
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(!c.name.empty()) return c.name;
    }
    std::lock_guard<std::mutex> hold(SettingsLock);
    for(size_t k=0;k<Known.size();++k) if(Known[k].address==c.text) return Known[k].name;
    return std::string();
}
void NamesLoop() {
    for(;;) {
        Options o=Current();
        std::vector<Console*> consoles=AllConsoles();
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            long long now=(long long)(Now()*1000);
            bool on=(c.answers && !c.offline) || (c.seenAt>=0 && now-c.seenAt<60000) || c.ftp==2;
            if(!on) continue;
            bool known;
            { std::lock_guard<std::mutex> hold(ConsoleLock); known=!c.name.empty(); }
            if(c.nameAt && now-c.nameAt<(long long)(1000*(known ? NameEverySeconds : NameRetrySeconds))) continue;
            LookName(c,o);
        }
        Sleep(2000);
    }
}

// Shows "This is <name> (<address>)" on the console's screen (see
// ConsoleNotify in aurora.h): when Aurora starts (see PushTo), with
// showName, and from the dashboard's Identify button.
bool ShowName(Console& c, const Options& o, std::string& error) {
    std::string name=NameOf(c);
    if(name.empty() && LookName(c,o)) name=NameOf(c);
    std::string text=name.empty() ? std::string("This is ")+c.text : "This is "+name+" ("+c.text+")";
    return ConsoleNotify(c.address,o.xbdmPort,text,error);
}

void PingLoop() {
    for(;;) {
        Options o=Current();
        double every=o.pingSeconds;
        std::vector<Console*> consoles=AllConsoles();
        for(size_t i=0;i<consoles.size() && every>0;++i) {
            Console& c=*consoles[i];
            long long now=(long long)(Now()*1000);
            if(c.offline && c.seenAt>c.offlineAt) BackOnline(c,"it sent a NetISO request");
            if(c.suspectAt) {
                if(c.seenAt>c.suspectAt) { NotSuspect(c); c.missed=0; }
                else if(c.connections<=0) GoOffline(c,now);
                else if(now-c.suspectAt>=SuspectSeconds*1000) {
                    if(!c.toldNoPings.exchange(true)) XboxLog(c,"doesn't answer pings, but its NetISO connection does, so it's on.");
                    NotSuspect(c);
                    c.missed=0;
                }
                continue;
            }
            if(now<c.pingAt) continue;
            bool idle=now-std::max(c.seenAt.load(),c.answeredAt.load())>=IdleSeconds*1000;
            c.pingAt=now+(long long)(1000*(idle && !c.answers ? IdleProbeSeconds : every));
            if(c.seenAt>=0 && now-c.seenAt<every*1000) { c.missed=0; continue; }  // NetISO shows it's on.
            int ms=Knock(c.address,o.ftpPort,PingTimeoutMs);
            if(ms>=0) {
                c.pingMs=ms; c.answers=true; c.answered=true; c.missed=0; c.toldNoPings=false;
                c.answeredAt=(long long)(Now()*1000);
                if(c.offline) BackOnline(c,"it answers pings again");
                continue;
            }
            c.answers=false;
            if(++c.missed>=OfflinePings && c.answered && !c.offline) {
                if(c.connections<=0) GoOffline(c,now);
                else { c.suspectAt=now; QuickKeepalives(c,true); }
            }
        }
        Sleep(1000);
    }
}

// Each second, what each console was sent in it, for the dashboard's chart.
void RateLoop() {
    for(;;) {
        long long second=(long long)Now();
        std::vector<Console*> consoles=AllConsoles();
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            if(second!=RateSecond) {
                double total=0;
                for(size_t i=0;i<consoles.size();++i) {
                    Console& c=*consoles[i];
                    U64 sent=c.sent;
                    double rate=sent>=c.counted ? double(sent-c.counted) : 0;
                    c.counted=sent;
                    c.rate[second%RateSeconds]=rate; c.rateSecond[second%RateSeconds]=second;
                    total+=rate;
                }
                stats::AddStreamed((unsigned long long)total);
                Peak=std::max(Peak,total);
                RateSecond=second;
            }
        }
        Sleep(1000);
    }
}

// Keeps Windows awake (see system.h) while a console plays a game from this
// server, and for AwakeSeconds after the last read: a game whose disc goes
// with the computer sleeping crashes. Then Windows may sleep again.
#ifdef _WIN32
const double AwakeSeconds = 600;
void AwakeLoop() {
    bool awake=false;
    U64 counted=0;
    double readAt=-AwakeSeconds;
    for(;;) {
        U64 sent=0;
        bool playing=false;
        std::vector<Console*> consoles=AllConsoles();
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            for(size_t i=0;i<consoles.size();++i) {
                const Console& c=*consoles[i];
                sent+=c.sent;
                playing=playing || (c.connections>0 && !c.mounted.empty() && !c.inAurora && !c.offline);
            }
        }
        if(sent!=counted) { counted=sent; readAt=Now(); }
        bool want=Current().keepAwake && (playing || Now()-readAt<AwakeSeconds);
        if(want!=awake) {
            KeepAwake(want);
            awake=want;
            if(want) Log("Keeping this computer awake while a console plays.");
            else Log("This computer may sleep again: no console has played for %.0f minutes.",AwakeSeconds/60);
        }
        Sleep(5000);
    }
}
#endif

// One client connection, speaking the protocol as tuxuser/netiso-srv does
// (src/main.rs), except that every request and reply is read and sent whole,
// the ISO list is read again whenever a client starts listing (index 0), so
// new ISOs show up without a restart, an empty mount name mounts nothing, and
// a read past the end gets zeros there instead of a closed connection.
class Connection {
public:
    Connection(SOCKET socket, DWORD address) : socket_(socket), address_(address), console_(NULL), pastEnd_(false) {
        AddressText(address,peer_,sizeof(peer_));
        verbose_=Current().verbose;
        quiet_=Loopback(address) && !verbose_;  // The push's own connection.
    }
    ~Connection() {
        if(console_) {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            console_->sockets.erase(socket_);
        }
        closesocket(socket_);
        if(console_) --console_->connections;
    }
    void Run() {
        if(!quiet_) Log("%s connected.",peer_);
        unsigned char request[Header];
        while(ReceiveAll(request,Header)) {
            if(memcmp(request,"ISVR",4)) { Log("%s sent something that isn't a NetISO request; closing.",peer_); break; }
            int command=(request[4]<<8)|request[5];
            DWORD index=DWORD((request[6]<<8)|request[7]);
            U64 offset=(U64(Read32(request+8))<<32)|Read32(request+12);
            DWORD length=Read32(request+16);
            if(command!=Ping) expectingAdapter_=false;
            if(verbose_ && !(command==Ping && index==consoleping::Adapter))
                Log("%s: command %d, index %u, offset %llu, length %u",peer_,command,index,(unsigned long long)offset,length);
            // NetDiscParty.xex's own: it isn't the console's disc drive, so
            // its connection doesn't count as one (Attach).
            if(command==PartyWait || command==PartySpinAsk || command==PartySignIn || command==PartyEditAsk || command==PartyJobAsk) {
                if(!PartyRequest(command,index,offset,length)) break;
                continue;
            }
            if(!console_) Attach();
            if(console_) console_->seenAt=(long long)(Now()*1000);
            if(!Handle(command,index,offset,length)) break;
        }
        if(!quiet_) Log("%s disconnected.",peer_);
    }
private:
    // Its console, found by its first NetISO request: anything else that
    // connects (a port scan, say) isn't taken for an Xbox, which would get
    // the FTP login on its next push.
    void Attach() {
        bool added;
        console_=ConsoleAt(address_,&added);
        if(!console_) return;
        console_->seenAt=(long long)(Now()*1000);
        // A first connection is Aurora (re)starting, its NetISO plugin listing
        // the games: its installed games may have changed meanwhile.
        if(++console_->connections==1) console_->recheck=true;
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            console_->sockets.insert(socket_);
        }
        if(added) {
            if(Current().push && console_->push) Log("Found an Xbox at %s; its game folders are kept up to date.",console_->text);
            else Log("Found an Xbox at %s.",console_->text);
            XboxEvent(*console_,EventXbox,"Connected for the first time",std::string("New console at ")+console_->text);
        }
    }
    bool ReceiveAll(unsigned char* data, DWORD count) {
        while(count) {
            int got=recv(socket_,reinterpret_cast<char*>(data),int(count),0);
            if(got<=0) return false;
            data+=got; count-=DWORD(got);
        }
        return true;
    }
    bool SendAll(const unsigned char* data, size_t count) {
        while(count) {
            int part=count>(1<<20) ? (1<<20) : int(count);
            int sent=send(socket_,reinterpret_cast<const char*>(data),part,0);
            if(sent<=0) return false;
            data+=sent; count-=size_t(sent);
        }
        return true;
    }
    bool Send32(DWORD value) { unsigned char reply[4]; Write32(reply,value); return SendAll(reply,4); }
    // NetDiscParty.xex (party/main.cpp): PartyWait sends the party as text
    // (PartyText) once its version isn't offset any more (at once for 0),
    // or after length milliseconds (at most PartyWaitMost); PartySpinAsk
    // spins the wheel from the Gamemaster's console: index 1 for teams
    // (length of them; 0: the party's), 2 to pick one guest. Each reply is
    // its length (4 bytes) and then text: the party, or "ok", or "error" and
    // a sentence after a tab. PartySignIn says a guest signed in on the
    // console's NetDiscParty.xex: index is the seat (0-3) and the controller
    // (0-3) times 256, with 0x8000 when the controller signed out instead;
    // offset is the profile's XUID; length bytes of its gamertag follow the
    // request. PartyWait's index is the app's build (NETDISC_BUILD_STAMP; 0
    // from older ones). PartyEditAsk changes the party from a console: length
    // bytes of text follow (a command and its fields, tab-separated: see
    // PartyEdit); the reply is "ok" (a sentence after a tab, maybe) or "error".
    enum { PartyWaitMost = 30000, GamertagBytesMost = 64, SignedOut = 0x8000, EditBytesMost = 512, JobBytesMost = 16384 };
    bool SendText(const std::string& text) { return Send32(DWORD(text.size())) && SendAll(reinterpret_cast<const unsigned char*>(text.data()),text.size()); }
    bool PartyRequest(int command, DWORD index, U64 offset, DWORD length) {
        // The guests' names go to the Xboxes only (as --xbox and the
        // settings' xboxes list them, else anything but this computer).
        std::string gamertag, edit;
        if(command==PartyEditAsk) {
            if(length>EditBytesMost) { Log("%s sent a party change of %u bytes; closing.",peer_,length); return false; }
            std::vector<unsigned char> text(length+1);
            if(length && !ReceiveAll(text.data(),length)) return false;
            edit.assign(reinterpret_cast<const char*>(text.data()),length);
        }
        if(command==PartyJobAsk) {
            if(length>JobBytesMost) { Log("%s sent %u bytes about a profile job; closing.",peer_,length); return false; }
            std::vector<unsigned char> text(length+1);
            if(length && !ReceiveAll(text.data(),length)) return false;
            edit.assign(reinterpret_cast<const char*>(text.data()),length);
        }
        if(command==PartySignIn) {
            // Read first: it's part of the request, whatever the answer.
            if(length>GamertagBytesMost) { Log("%s sent a gamertag of %u bytes; closing.",peer_,length); return false; }
            char text[GamertagBytesMost];
            if(length && !ReceiveAll(reinterpret_cast<unsigned char*>(text),length)) return false;
            gamertag.assign(text,length);
            for(size_t i=0;i<gamertag.size();++i) if((unsigned char)gamertag[i]<32) gamertag[i]=' ';
        }
        if(!FromXbox(address_)) return SendText("error\tThis isn't one of NetDisc360's Xboxes.\n");
        if(command==PartyJobAsk) return SendText(PartyAppJobAnswer(peer_,int(index),edit));
        if(command==PartyEditAsk) {
            std::string said, error=PartyEdit(peer_,edit,said);
            return SendText(error.empty() ? "ok\t"+said+"\n" : "error\t"+error+"\n");
        }
        if(command==PartyWait) {
            { std::lock_guard<std::mutex> hold(WheelSeenLock); WheelSeen[peer_]=Now(); WheelBuild[peer_]=index; }
            unsigned long long version=WaitForParty(offset,int(std::min<DWORD>(length,PartyWaitMost)));
            { std::lock_guard<std::mutex> hold(WheelSeenLock); WheelSeen[peer_]=Now(); }
            return SendText(PartyText(version,peer_));
        }
        if(command==PartySignIn) {
            std::string error=SignIn(int(index&0xFF),int((index>>8)&0x7F),(index&SignedOut)!=0,offset,gamertag);
            return SendText(error.empty() ? std::string("ok\n") : "error\t"+error+"\n");
        }
        Party p=CurrentParty();
        std::string error, note;
        Spin spin;
        if(p.gamemaster!=peer_) error="Only the Gamemaster's console spins the wheel.";
        else if(index!=1 && index!=2) error="Ask for teams or one guest.";
        else if(index==1 && length && (length<TeamsLeast || length>TeamsMost)) error="Draw 2, 3 or 4 teams.";
        else {
            // Spun on the console: the party starts if it hadn't, and the
            // wheel opens on its other consoles that are in Aurora (they get
            // a long lead to open it).
            if(!p.active) {
                web::Value change; change.type=web::Value::Object;
                web::Value on; on.type=web::Value::Bool; on.boolean=true;
                change.fields.push_back(std::make_pair(std::string("active"),on));
                if(!ChangeParty(change,error)) return SendText("error\t"+error+"\n");
            }
            std::vector<Console*> others=WheelToOpen(peer_,false);
            if(StartSpin(index==2,int(length),std::string(),-1,NULL,others.empty() ? int(SpinLeadMs) : int(OpenLeadMs),spin,note,error)) {
                Log("%s spun the raffle wheel.",peer_);
                OpenWheels(others);
            }
        }
        return SendText(error.empty() ? std::string("ok\n") : "error\t"+error+"\n");
    }
    // A guest signed in (or a controller signed out) on this console's
    // NetDiscParty.xex; "" or why not.
    std::string SignIn(int seat, int controller, bool out, unsigned long long xuid, const std::string& gamertag) {
        if(controller>3) return "There are four controllers.";
        std::string name;
        {
            std::lock_guard<std::mutex> hold(PartyLock);
            std::vector<PartySignInRecord>& had=SignIns[peer_];
            if(out) {
                for(size_t i=had.size();i-->0;) if(had[i].controller==controller) had.erase(had.begin()+i);
            } else {
                for(size_t i=0;i<TheParty.seats.size() && name.empty();++i)
                    if(TheParty.seats[i].first==peer_ && seat>=0 && size_t(seat)<TheParty.seats[i].second.size()) name=TheParty.seats[i].second[seat];
                if(name.empty()) return "No one sits in that seat on this console.";
                for(size_t i=had.size();i-->0;) if(had[i].controller==controller || SameName(had[i].name,name)) had.erase(had.begin()+i);
                PartySignInRecord r; r.name=name; r.gamertag=gamertag; r.controller=controller; r.xuid=xuid;
                had.push_back(r);
            }
        }
        PartyBusy();
        if(out) Log("%s: controller %d signed out on the party screen.",peer_,controller+1);
        else Log("%s: %s signed in on controller %d (%s).",peer_,name.c_str(),controller+1,gamertag.empty() ? "no gamertag" : gamertag.c_str());
        if(!out && xuid) { AdoptGuestProfile(name,xuid,gamertag,peer_); PlaysOn(name,xuid,peer_); }
        PartyNews();
        // Their progress here goes to the other consoles while they're away.
        if(out) PushSeatProfilesSoon();
        return std::string();
    }
    bool Handle(int command, DWORD index, U64 offset, DWORD length) {
        switch(command) {
        case Ping: {
            if(index==consoleping::Probe && offset==consoleping::Version && !length && !identified_) {
                expectingAdapter_=true;
                return SendAll(reinterpret_cast<const unsigned char*>(consoleping::Accept),8);
            }
            if(expectingAdapter_ && console_ && index==consoleping::Adapter && !length && offset && offset!=~U64(0)) {
                std::string token=Lower(Hex8(DWORD(offset>>32))+Hex8(DWORD(offset)));
                std::lock_guard<std::mutex> hold(ConsoleLock);
                if(console_->identity.SetAdapter(token)) console_->nameAt=0;
                identified_=true;
            }
            expectingAdapter_=false;
            return SendAll(reinterpret_cast<const unsigned char*>("ISVRokOK"),8);
        }
        case GetIsoSize: {
            unsigned char reply[8];
            Write32(reply,iso_.IsOpen() ? DWORD(iso_.Size()/IsvrSector) : 0); Write32(reply+4,IsvrSector);
            return SendAll(reply,8);
        }
        case HasType1File: return Send32(0);
        case ReadData: {
            // Like netiso-srv, nothing mounted gets no reply. Bytes past the
            // end are zeros: netiso-srv closes the connection, which takes the
            // disc away from a game that read 4 KB at an ISO's last sector.
            if(!iso_.IsOpen()) return true;
            if(length>MaxReadBytes) { Log("%s asked for %u bytes at once; closing.",peer_,length); return false; }
            U64 size=iso_.Size();
            DWORD inside=offset>=size ? 0 : DWORD(std::min<U64>(length,size-offset));
            buffer_.resize(length);
            if(inside && !iso_.Read(offset,buffer_.data(),inside)) { Log("Reading %s failed; closing %s.",mounted_.c_str(),peer_); return false; }
            if(inside<length) {
                memset(buffer_.data()+inside,0,length-inside);
                if(!pastEnd_) Log("%s asked for bytes %llu-%llu of a %llu-byte disc; sending zeros past its end.",peer_,(unsigned long long)offset,(unsigned long long)(offset+length),(unsigned long long)size);
                pastEnd_=true;
            }
            if(!SendAll(buffer_.data(),length)) return false;
            // A mount counts as a play once the game reads: NetISO mounts
            // its last disc again as the console starts, which reads little.
            readSinceMount_+=length;
            if(playPending_ && readSinceMount_>=PlayBytes) { playPending_=false; PlayStarted(*console_,mounted_,mountedTitle_); }
            if(console_) {
                console_->sent+=length;
                if(console_->inAurora && console_->sent-console_->sentInAurora>RelaunchBytes) {  // In a game again.
                    console_->inAurora=false;
                    PlayStarted(*console_,mounted_,mountedTitle_);
                    console_->probeAt=(long long)((Now()+GameProbeSeconds)*1000);
                }
            }
            return true;
        }
        case GetIsoName: {
            if(length>MaxNameBytes) return false;
            if(!index || index>listing_.size()) listing_=LatestGames();
            std::vector<unsigned char> reply(length,0);
            if(index<listing_.size()) memcpy(reply.data(),listing_[index].name.data(),std::min<size_t>(length,listing_[index].name.size()));
            return SendAll(reply.data(),reply.size());
        }
        case MountIso: {
            if(length>MaxNameBytes) return false;
            std::vector<unsigned char> raw(length);
            if(length && !ReceiveAll(raw.data(),length)) return false;
            return Send32(Mount(std::string(raw.begin(),raw.end())));
        }
        default:
            Log("%s sent unknown command %d; closing.",peer_,command);
            return false;
        }
    }
    DWORD Mount(const std::string& raw) {
        // "\<iso>\Mount\" from the plugin's folders, or a bare name.
        std::string name;
        for(size_t i=0;i<raw.size();) {
            if(!raw.compare(i,6,"\\Mount")) { i+=6; continue; }
            if(raw[i]!='\\' && raw[i]) name+=raw[i];
            ++i;
        }
        if(name=="[Disable Current ISO]") {
            if(!quiet_) Log("%s: unmounting %s.",peer_,mounted_.empty() ? "nothing" : mounted_.c_str());
            iso_.Close(); mounted_.clear();
            Mounted();
            return 0;
        }
        std::vector<IsoFile> isos=LatestGames();
        const IsoFile* found=Find(isos,name);
        if(!found && !name.empty() && MayLookNow()) {  // Added since the latest look, perhaps.
            isos=Isos();
            found=Find(isos,name);
            ScanSoon=true;
        } else if(!found && !name.empty()) ScanSoon=true;
        if(!found) { Log("%s asked to mount \"%s\", which isn't here.",peer_,name.c_str()); return 0; }
        if(!iso_.Open(*found)) { Log("%s: couldn't open %s: %s.",peer_,found->path.c_str(),iso_.Note().c_str()); mounted_.clear(); Mounted(); return 0; }
        mounted_=found->name; mountedTitle_=found->titleId; pastEnd_=false;
        readSinceMount_=0; playPending_=console_!=NULL;
        Mounted();
        if(console_) { console_->inAurora=false; console_->probeAt=(long long)((Now()+FirstProbeSeconds)*1000); ++GameStarts; stats::AddStart(); }
        if(!quiet_) {
            if(found->kind==DiscIso && iso_.Note()=="ISO") Log("%s: mounted %s.",peer_,found->name.c_str());
            else Log("%s: mounted %s (%s).",peer_,found->name.c_str(),iso_.Note().c_str());
            if(console_) XboxEvent(*console_,EventPlay,WithoutIso(found->name)+" started");
            else Event(EventPlay,"%s started on %s",WithoutIso(found->name).c_str(),peer_);
        }
        return 1;
    }
    static const IsoFile* Find(const std::vector<IsoFile>& isos, const std::string& name) {
        const IsoFile* found=NULL;
        for(size_t i=0;i<isos.size() && !found && !name.empty();++i) if(!_stricmp(isos[i].name.c_str(),name.c_str())) found=&isos[i];
        // netiso-srv takes the first ISO whose name ends with the request.
        for(size_t i=0;i<isos.size() && !found && !name.empty();++i)
            if(isos[i].name.size()>=name.size() && !_stricmp(isos[i].name.c_str()+isos[i].name.size()-name.size(),name.c_str())) found=&isos[i];
        return found;
    }
    // The console's disc is the one its latest mount asked for.
    void Mounted() {
        if(!console_) return;
        std::lock_guard<std::mutex> hold(ConsoleLock);
        console_->mounted=mounted_;
    }
    SOCKET socket_;
    DWORD address_;
    Console* console_;
    char peer_[16];
    bool quiet_, verbose_;  // verbose_: -v, copied once (Settings changes under its lock).
    std::vector<IsoFile> listing_;
    IsoReader iso_;
    std::string mounted_;
    DWORD mountedTitle_=0;
    U64 readSinceMount_=0;
    bool playPending_=false;  // The mount isn't counted as a play yet.
    std::vector<unsigned char> buffer_;
    bool pastEnd_;  // A read past the end of this mount was logged.
    bool expectingAdapter_=false, identified_=false;
};

// Connections at once from one address. A console uses a few (NetISO, a
// launcher, the plugin's disc swap); many more is something else on the
// network, which would otherwise get a thread for each. This PC's own (the
// push's) aren't counted.
enum { MaxConnectionsFrom = 16 };
std::mutex OpenLock;
std::map<DWORD,int> OpenFrom;

void Serve(SOCKET listener) {
    long long refusedAt=0;
    for(;;) {
        sockaddr_in from; AddressLength size=sizeof(from);
        SOCKET client=accept(listener,reinterpret_cast<sockaddr*>(&from),&size);
        if(client==INVALID_SOCKET) { Sleep(100); continue; }
        DWORD address=from.sin_addr.s_addr;
        bool counted=!Loopback(address);
        if(counted) {
            std::lock_guard<std::mutex> hold(OpenLock);
            if(OpenFrom[address]>=MaxConnectionsFrom) {
                closesocket(client);
                long long now=(long long)Now();
                if(now-refusedAt>=60) {
                    refusedAt=now;
                    char text[16]; AddressText(address,text,sizeof(text));
                    Log("Refused a connection from %s: it has %d open already.",text,int(MaxConnectionsFrom));
                }
                continue;
            }
            ++OpenFrom[address];
        }
        int on=1;
        setsockopt(client,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&on),sizeof(on));
        setsockopt(client,SOL_SOCKET,SO_KEEPALIVE,reinterpret_cast<const char*>(&on),sizeof(on));
        // An Xbox already known is seen at once (its network is up); a new
        // one once it sends a request (Connection::Attach).
        if(Console* known=ConsoleIfKnown(address)) known->seenAt=(long long)(Now()*1000);
        std::thread([client,address,counted]() {
            Connection(client,address).Run();
            if(counted) {
                std::lock_guard<std::mutex> hold(OpenLock);
                if(!--OpenFrom[address]) OpenFrom.erase(address);
            }
        }).detach();
    }
}

// Aurora's Xbox 360 category -------------------------------------------------

// Aurora files the launchers as Unsigned, since they aren't retail-signed,
// and its "Xbox 360" category shows only retail games. Its filter is a Lua
// script, so the category gets one more rule. An Aurora update puts the
// original back, so it is checked whenever the Xbox comes back.
const char FilterScript[] = "/Media/Scripts/Content/FilterFunctions.lua";
const char FilterOriginal[] =
    "function GameListFilterXbox360(Content)\n"
    "   -- Add only legit xbox 360 games\n"
    "   return Content.Group == ContentGroup.Xbox360\n"
    "end";
const char FilterNetIsoBefore[] =  // As servers before the install disc filter wrote it.
    "function GameListFilterXbox360(Content)\n"
    "   -- Add only legit xbox 360 games\n"
    "   return Content.Group == ContentGroup.Xbox360 or GameListFilterNetIso(Content)\n"
    "end\n"
    "\n"
    "-- NetDisc 360: the game launchers in Hdd1:\\NetISO play retail discs\n"
    "-- from the NetISO server, so they count as Xbox 360 games here. Aurora files\n"
    "-- them as Unsigned because they aren't retail-signed. The NetISO Sync app\n"
    "-- itself stays out.\n"
    "function GameListFilterNetIso(Content)\n"
    "   local directory = '\\\\' .. string.lower(Content.Directory or '')\n"
    "   return string.find(directory, '\\\\netiso\\\\', 1, true) ~= nil and string.find(directory, '\\\\netiso\\\\netiso sync', 1, true) == nil\n"
    "end";
// As the first servers wrote it, when the project was "NetISO for Aurora".
const char FilterNetIsoFirst[] =
    "function GameListFilterXbox360(Content)\n"
    "   -- Add only legit xbox 360 games\n"
    "   return Content.Group == ContentGroup.Xbox360 or GameListFilterNetIso(Content)\n"
    "end\n"
    "\n"
    "-- NetISO for Aurora: the game launchers in Hdd1:\\NetISO play retail discs\n"
    "-- from the NetISO server, so they count as Xbox 360 games here. Aurora files\n"
    "-- them as Unsigned because they aren't retail-signed. The NetISO Sync app\n"
    "-- itself stays out.\n"
    "function GameListFilterNetIso(Content)\n"
    "   local directory = '\\\\' .. string.lower(Content.Directory or '')\n"
    "   return string.find(directory, '\\\\netiso\\\\', 1, true) ~= nil and string.find(directory, '\\\\netiso\\\\netiso sync', 1, true) == nil\n"
    "end";
// As servers before the NetDisc360 folders wrote it; the server knew its own
// edit by these exact words, so they keep the name as it was then ("NetDisc 360").
const char FilterNetIso[] =
    "function GameListFilterXbox360(Content)\n"
    "   -- Add only legit xbox 360 games\n"
    "   return Content.Group == ContentGroup.Xbox360 or GameListFilterNetIso(Content)\n"
    "end\n"
    "\n"
    "-- NetDisc 360: the game launchers in Hdd1:\\NetISO play retail discs\n"
    "-- from the NetISO server, so they count as Xbox 360 games here. Aurora files\n"
    "-- them as Unsigned because they aren't retail-signed. The NetISO Sync app\n"
    "-- itself stays out, and so do install discs, which their game's tile\n"
    "-- starts (NetDiscInstallDisc is in User\\Scripts\\Content\\Filters).\n"
    "function GameListFilterNetIso(Content)\n"
    "   local directory = '\\\\' .. string.lower(Content.Directory or '')\n"
    "   return string.find(directory, '\\\\netiso\\\\', 1, true) ~= nil and string.find(directory, '\\\\netiso\\\\netiso sync', 1, true) == nil\n"
    "      and not (NetDiscInstallDisc ~= nil and NetDiscInstallDisc(Content))\n"
    "end";
// This server's edit. The tiles are in Hdd1:\NetDisc360\Games, or in
// Hdd1:\NetISO on a console whose tiles haven't moved yet (MoveOldFolder).
const char FilterNetDisc[] =
    "function GameListFilterXbox360(Content)\n"
    "   -- Add only legit xbox 360 games\n"
    "   return Content.Group == ContentGroup.Xbox360 or GameListFilterNetIso(Content)\n"
    "end\n"
    "\n"
    "-- NetDisc360: its game tiles in Hdd1:\\NetDisc360\\Games (Hdd1:\\NetISO before)\n"
    "-- play retail discs from the PC, so they count as Xbox 360 games here.\n"
    "-- Aurora files them as Unsigned because they aren't retail-signed. The\n"
    "-- NetISO Sync app itself stays out, and so do install discs, which their\n"
    "-- game's tile starts (NetDiscInstallDisc is in User\\Scripts\\Content\\Filters).\n"
    "function GameListFilterNetIso(Content)\n"
    "   local directory = '\\\\' .. string.lower(Content.Directory or '')\n"
    "   return (string.find(directory, '\\\\netdisc360\\\\games\\\\', 1, true) ~= nil or string.find(directory, '\\\\netiso\\\\', 1, true) ~= nil)\n"
    "      and string.find(directory, '\\\\netiso sync', 1, true) == nil\n"
    "      and not (NetDiscInstallDisc ~= nil and NetDiscInstallDisc(Content))\n"
    "end";

std::string Lines(const char* text, bool crlf) {
    std::string out;
    for(const char* p=text;*p;++p) { if(*p=='\n' && crlf) out+='\r'; out+=*p; }
    return out;
}

// Writes data to path and reads it back: a connection lost during the upload
// leaves the file cut short, which for Aurora's own script would break it.
bool StoreChecked(FtpClient& ftp, const std::string& path, const std::string& data) {
    std::vector<unsigned char> back;
    // As bytes: a char above 0x7F isn't equal to the same unsigned char.
    return ftp.Store(path.c_str(),data.data(),data.size()) && ftp.Retrieve(path.c_str(),back,data.size()+1) &&
           back.size()==data.size() && (data.empty() || !memcmp(back.data(),data.data(),data.size()));
}

void GuardFilter(const Console& console, FtpClient& ftp, bool announce, const Options& o) {
    std::string path=o.aurora+FilterScript;
    std::vector<unsigned char> data;
    if(!ftp.Retrieve(path.c_str(),data,1<<20)) {
        if(announce) XboxLog(console,"couldn't read Aurora's %s (%s); the Xbox 360 category is left alone. --aurora names Aurora's folder.",path.c_str(),ftp.Error());
        return;
    }
    std::string text(data.begin(),data.end());
    bool crlf=text.find("\r\n")!=std::string::npos;
    if(text.find(Lines(FilterNetDisc,crlf))!=std::string::npos) {
        if(announce) XboxLog(console,"Aurora's Xbox 360 category includes the NetDisc360 games.");
        return;
    }
    // An earlier server's edit gets this one's, without a new backup.
    const char* const earlier[]={FilterNetIso,FilterNetIsoBefore,FilterNetIsoFirst};
    size_t at;
    for(size_t k=0;k<sizeof(earlier)/sizeof(earlier[0]);++k) {
        std::string before=Lines(earlier[k],crlf);
        at=text.find(before);
        if(at==std::string::npos) continue;
        std::string edited=text.substr(0,at)+Lines(FilterNetDisc,crlf)+text.substr(at+before.size());
        if(StoreChecked(ftp,path,edited))
            XboxLog(console,"updated NetDisc360's rule in Aurora's Xbox 360 category (%s): it takes the games in %s and leaves install discs out. Restart Aurora to see it.",
                    path.c_str(),o.xboxFolder.c_str());
        else {
            XboxLog(console,"couldn't update Aurora's Xbox 360 category: %s",ftp.Error());
            StoreChecked(ftp,path,text);
        }
        return;
    }
    if(text.find("GameListFilterNetIso")!=std::string::npos) {
        if(announce) XboxLog(console,"Aurora's Xbox 360 category has a NetISO rule this program doesn't know, so it is left alone.");
        return;
    }
    std::string original=Lines(FilterOriginal,crlf);
    std::string backup=path+".before-netiso";
    at=text.find(original);
    if(at==std::string::npos) {
        // Our edit cut short by a lost connection: written again in full
        // from the original kept beside it.
        std::vector<unsigned char> kept;
        if(!text.empty() && ftp.Retrieve(backup.c_str(),kept,1<<20)) {
            std::string first(kept.begin(),kept.end());
            bool keptCrlf=first.find("\r\n")!=std::string::npos;
            std::string firstOriginal=Lines(FilterOriginal,keptCrlf);
            size_t from=first.find(firstOriginal);
            if(from!=std::string::npos) {
                std::string whole=first.substr(0,from)+Lines(FilterNetDisc,keptCrlf)+first.substr(from+firstOriginal.size());
                if(text.size()<whole.size() && !whole.compare(0,text.size(),text)) {
                    if(StoreChecked(ftp,path,whole)) XboxLog(console,"Aurora's %s was cut short; wrote it again in full.",path.c_str());
                    else XboxLog(console,"Aurora's %s is cut short, and writing it again failed: %s",path.c_str(),ftp.Error());
                    return;
                }
            }
        }
        if(announce) XboxLog(console,"Aurora's Xbox 360 filter isn't the one this program knows, so it is left alone; the NetISO games show under All.");
        return;
    }
    std::string edited=text.substr(0,at)+Lines(FilterNetDisc,crlf)+text.substr(at+original.size());
    if(!StoreChecked(ftp,backup,text) || !StoreChecked(ftp,path,edited)) {
        XboxLog(console,"couldn't update Aurora's Xbox 360 category: %s",ftp.Error());
        XboxEvent(console,EventWarning,"Couldn't add the games to Aurora's Xbox 360 category");
        StoreChecked(ftp,path,text);  // The original back, should the edit have got there cut short.
        return;
    }
    XboxLog(console,"added the NetDisc360 games to Aurora's Xbox 360 category (%s; the original is kept as %s). Restart Aurora to see it.",path.c_str(),backup.c_str());
    XboxEvent(console,EventGood,"Games added to Aurora's Xbox 360 category; restart Aurora to see them there",
              std::string("Games added to Aurora's Xbox 360 category on ")+console.text+"; restart Aurora to see them there");
}

// Install and content discs (see discmap.h) are started from their game's
// tile, which offers the install, so Aurora needn't list their own tiles.
// This user filter of ours hides them (Filters, User, "Hide install discs"),
// and the Xbox 360 category leaves them out (FilterNetDisc). They are told
// apart by Title ID and Media ID, which Aurora reads from their launchers.
const char InstallFilterScript[] = "/User/Scripts/Content/Filters/NetDiscInstallDiscs.lua";
std::string InstallFilter() {
    std::map<DWORD,std::set<DWORD> > discs;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size();++i) {
            const IsoFile& g=GamesList[i];
            if((g.role=="install" || g.role=="content") && g.titleId && g.mediaId) discs[g.titleId].insert(g.mediaId);
        }
    }
    if(discs.empty()) return std::string();
    std::string text=
        "-- Written by NetDisc360, which keeps it up to date: the install discs\r\n"
        "-- and content discs of its games, by Title ID and Media ID. Each is\r\n"
        "-- started from its game's tile, which offers the install, so this filter\r\n"
        "-- hides their own tiles. Aurora's Xbox 360 category leaves them out too.\r\n"
        "NetDiscInstallDiscs = {\r\n";
    for(std::map<DWORD,std::set<DWORD> >::const_iterator t=discs.begin();t!=discs.end();++t) {
        char line[64]; _snprintf_s(line,sizeof(line),_TRUNCATE,"   [0x%08X] = {",t->first);
        text+=line;
        for(std::set<DWORD>::const_iterator m=t->second.begin();m!=t->second.end();++m) {
            _snprintf_s(line,sizeof(line),_TRUNCATE," [0x%08X] = true,",*m);
            text+=line;
        }
        text+=" },\r\n";
    }
    text+=
        "}\r\n"
        "\r\n"
        "-- Aurora may hand IDs over as signed numbers.\r\n"
        "local function NetDiscId(id)\r\n"
        "   if id ~= nil and id < 0 then return id + 4294967296 end\r\n"
        "   return id\r\n"
        "end\r\n"
        "\r\n"
        "function NetDiscInstallDisc(Content)\r\n"
        "   local discs = NetDiscInstallDiscs[NetDiscId(Content.TitleId)]\r\n"
        "   return discs ~= nil and discs[NetDiscId(Content.MediaId)] == true\r\n"
        "end\r\n"
        "\r\n"
        "GameListFilterCategories.User[\"Hide install discs\"] = function(Content)\r\n"
        "   return not NetDiscInstallDisc(Content)\r\n"
        "end\r\n";
    return text;
}
// Aurora's "Recently added" filter (Filters, User): the games the server
// first saw in the last RecentDays days (NoteFirstSeen), by Title ID and
// Media ID like the install disc filter. Written with the game folders;
// Aurora reads it when it starts.
const char RecentFilterScript[] = "/User/Scripts/Content/Filters/NetDiscRecent.lua";
const int RecentDays = 30;
std::string RecentFilter() {
    std::set<std::string> recent=SeenSince((long long)time(NULL)-RecentDays*86400LL);
    std::map<DWORD,std::set<DWORD> > games;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size();++i) {
            const IsoFile& g=GamesList[i];
            if(g.titleId && g.mediaId && recent.count(g.name)) games[g.titleId].insert(g.mediaId);
        }
    }
    char head[512];
    _snprintf_s(head,sizeof(head),_TRUNCATE,
        "-- Written by NetDisc360, which keeps it up to date: the games it first\r\n"
        "-- saw in the last %d days, by Title ID and Media ID. Aurora reads it\r\n"
        "-- when it starts.\r\n"
        "NetDiscRecentGames = {\r\n",RecentDays);
    std::string text=head;
    for(std::map<DWORD,std::set<DWORD> >::const_iterator t=games.begin();t!=games.end();++t) {
        char line[64]; _snprintf_s(line,sizeof(line),_TRUNCATE,"   [0x%08X] = {",t->first);
        text+=line;
        for(std::set<DWORD>::const_iterator m=t->second.begin();m!=t->second.end();++m) {
            _snprintf_s(line,sizeof(line),_TRUNCATE," [0x%08X] = true,",*m);
            text+=line;
        }
        text+=" },\r\n";
    }
    text+=
        "}\r\n"
        "\r\n"
        "-- Aurora may hand IDs over as signed numbers.\r\n"
        "local function NetDiscRecentId(id)\r\n"
        "   if id ~= nil and id < 0 then return id + 4294967296 end\r\n"
        "   return id\r\n"
        "end\r\n"
        "\r\n"
        "GameListFilterCategories.User[\"Recently added\"] = function(Content)\r\n"
        "   local discs = NetDiscRecentGames[NetDiscRecentId(Content.TitleId)]\r\n"
        "   return discs ~= nil and discs[NetDiscRecentId(Content.MediaId)] == true\r\n"
        "end\r\n";
    return text;
}
int RefreshRemote(FtpClient& ftp, const std::string& path, const std::vector<unsigned char>& data);
void EnsureFolder(FtpClient& ftp, const std::string& folder);
void EnsureFolders(FtpClient& ftp, const std::string& folder);
void RefreshRecentFilter(const Console& console, FtpClient& ftp, const Options& o) {
    std::string text=RecentFilter();
    std::string path=o.aurora+RecentFilterScript;
    if(!ftp.Enters(o.aurora.c_str())) return;  // GuardFilter tells about that.
    // An Aurora that has no user filters yet has no folder for them either.
    const std::string script=RecentFilterScript;
    for(size_t at=1;(at=script.find('/',at))!=std::string::npos;++at) EnsureFolder(ftp,o.aurora+script.substr(0,at));
    int written=RefreshRemote(ftp,path,std::vector<unsigned char>(text.begin(),text.end()));
    if(written>0) XboxLog(console,"wrote Aurora's \"Recently added\" filter (%s); Aurora shows the change after it restarts (Filters, User).",path.c_str());
    else if(written<0) XboxLog(console,"couldn't write %s: %s",path.c_str(),ftp.Error());
}
void RefreshInstallFilter(const Console& console, FtpClient& ftp, const Options& o) {
    std::string text=InstallFilter();
    if(text.empty()) return;
    std::string path=o.aurora+InstallFilterScript;
    int written=RefreshRemote(ftp,path,std::vector<unsigned char>(text.begin(),text.end()));
    if(written>0) XboxLog(console,"wrote Aurora's \"Hide install discs\" filter (%s). Restart Aurora, then pick it under Filters, User.",path.c_str());
    else if(written<0) XboxLog(console,"couldn't write %s: %s",path.c_str(),ftp.Error());
}

// Aurora's art for NetDisc360, its party app and FastFTP360 ---------------------------------

// Aurora looks a title's cover up on XboxUnity by its Title ID, and XboxUnity
// has no entry for these homebrew apps (only its admins add homebrew
// titles), so Aurora keeps empty placeholders for them in its GameData
// folder: <Title ID>_<n>/GC (cover), BK (background) and GL (icon and banner)
// .asset files of 2048 bytes. The server fills those in with the art from
// art/aurora (see tools/aurora_asset.py). Art that is already there, whether
// Aurora's or someone's own, is left alone.
struct AppArt { DWORD titleId; const char* app; const char* folder; int ids[3]; std::vector<unsigned char> files[3]; };
AppArt AppArts[] = {
    {0xFFFF4E49,"NetDisc360","netdisc360",{IDR_ART_NETDISC_GC,IDR_ART_NETDISC_BK,IDR_ART_NETDISC_GL}},
    {0xFFFF4646,"FastFTP360","fastftp360",{IDR_ART_FASTFTP_GC,IDR_ART_FASTFTP_BK,IDR_ART_FASTFTP_GL}},
    {0xFFFF4E50,"NetDisc360 Party","netdiscparty",{IDR_ART_PARTY_GC,IDR_ART_PARTY_BK,IDR_ART_PARTY_GL}},
};
const char* const ArtKinds[3] = {"GC","BK","GL"};
const size_t ArtPlaceholder = 2048;  // An .asset file with no picture in it: the header alone.
const char GameDataFolder[] = "/Data/GameData";

bool BuiltIn(int id, std::vector<unsigned char>& out);
bool LoadFile(const std::string& path, std::vector<unsigned char>& out);
// From the exe's resources on Windows, or else from an aurora folder beside
// the launcher given with --launcher (in the Docker image,
// /usr/local/share/netdisc/aurora; see the Dockerfile).
void LoadAppArt(const Options& o) {
    std::string folder=o.launcherPath.substr(0,o.launcherPath.find_last_of("/\\")+1)+"aurora/";
    for(size_t a=0;a<sizeof(AppArts)/sizeof(AppArts[0]);++a)
        for(int k=0;k<3;++k) {
            AppArt& art=AppArts[a];
            char name[32]; _snprintf_s(name,sizeof(name),_TRUNCATE,"%s%08X.asset",ArtKinds[k],unsigned(art.titleId));
            if(!BuiltIn(art.ids[k],art.files[k]) && !o.launcherPath.empty()) LoadFile(folder+art.folder+"/"+name,art.files[k]);
        }
}

void GuardAppArt(const Console& console, FtpClient& ftp, const Options& o) {
    std::string root=o.aurora+GameDataFolder;
    std::vector<FtpEntry> entries;
    // Enters keeps the connection when the folder isn't there.
    if(!ftp.Enters(root.c_str()) || !ftp.List(root.c_str(),entries)) return;  // Aurora keeps its folder elsewhere; GuardFilter says so.
    for(size_t i=0;i<entries.size();++i) {
        unsigned titleId=0, number=0;
        char rest;
        if(!entries[i].folder || sscanf(entries[i].name.c_str(),"%8X_%8X%c",&titleId,&number,&rest)!=2) continue;
        for(size_t a=0;a<sizeof(AppArts)/sizeof(AppArts[0]);++a) {
            const AppArt& art=AppArts[a];
            if(art.titleId!=titleId) continue;
            int written=0;
            for(int k=0;k<3;++k) {
                if(art.files[k].empty()) continue;
                char name[32]; _snprintf_s(name,sizeof(name),_TRUNCATE,"/%s%08X.asset",ArtKinds[k],titleId);
                std::string path=root+"/"+entries[i].name+name;
                std::vector<unsigned char> old, back;
                // Bigger than a placeholder (or unreadable): there's art already.
                if(!ftp.Retrieve(path.c_str(),old,ArtPlaceholder) && !ftp.Missing()) continue;
                const std::vector<unsigned char>& data=art.files[k];
                if(ftp.Store(path.c_str(),data.data(),data.size()) && ftp.Retrieve(path.c_str(),back,data.size()+1) && back==data) ++written;
                else {
                    XboxLog(console,"couldn't write %s: %s",path.c_str(),ftp.Error());
                    if(!old.empty()) ftp.Store(path.c_str(),old.data(),old.size());  // The placeholder back, rather than a cut-short file.
                }
            }
            if(written) {
                XboxLog(console,"wrote %s's cover art to Aurora (%s/%s). Restart Aurora to see it.",art.app,root.c_str(),entries[i].name.c_str());
                XboxEvent(console,EventGood,std::string(art.app)+"'s cover art added to Aurora; restart Aurora to see it");
            }
        }
    }
}

// Pushing the game folders ---------------------------------------------------

// Sync keeps its lists in static buffers (it runs on the console too), so the
// consoles' threads push one at a time.
std::mutex SyncLock;
const Console* Pushing;  // The console Sync is writing to, for PushNote (under SyncLock).
std::string LastPushNote;  // Sync's latest note, the likely reason it stopped (under SyncLock).
void PushNote(const char* text) { LastPushNote=text; XboxLog(*Pushing,"%s",text); }
void PushProgress(int done, int total) { Pushing->pushTotal=total; Pushing->pushDone=done; }

// Writes data to path on the Xbox unless it already holds exactly that.
// 1 if written, 0 if current, -1 on failure.
int RefreshRemote(FtpClient& ftp, const std::string& path, const std::vector<unsigned char>& data) {
    std::vector<unsigned char> old;
    if(ftp.Retrieve(path.c_str(),old,data.size()+1) && old==data) return 0;
    return ftp.Store(path.c_str(),data.data(),data.size()) ? 1 : -1;
}

const char SyncFolder[]="NetISO Sync";
// The party wheel app's folder in the Xbox folder, as build.ps1 makes it (see OpenWheel).
const char WheelAppFolder[]="NetDisc360 Party";
// The LAN party app on every console, as a tile in Aurora (NetDisc360
// Party, in the Xbox folder): this server's copy, once each time it starts.
std::mutex PartyAppLock;
std::set<std::string> PartyAppPut;  // Under PartyAppLock.
void PutPartyApp(const Console& console, FtpClient& ftp, const Options& o) {
    if(WheelApp.empty()) return;
    {
        std::lock_guard<std::mutex> hold(PartyAppLock);
        if(PartyAppPut.count(console.text)) return;
    }
    std::string folder=o.xboxFolder+"/"+WheelAppFolder;
    EnsureFolder(ftp,folder);
    int wrote=RefreshRemote(ftp,folder+"/default.xex",WheelApp);
    if(wrote<0) { XboxLog(console,"couldn't put the LAN party app on it: %s",ftp.Error()); return; }
    if(wrote>0) XboxLog(console,"has the LAN party app (NetDisc360 Party) in Aurora now.");
    std::lock_guard<std::mutex> hold(PartyAppLock);
    PartyAppPut.insert(console.text);
}
// NetISO Sync's own folder, if it's there, gets this build's launcher and
// helper as they are (the launcher keeps its own Title ID, FFFF4E49): an
// older Sync can't read the launchers this server writes, and would only
// log errors.
void RefreshSyncApp(const Console& console, FtpClient& ftp, const std::vector<FtpEntry>& entries, const Options& o) {
    for(size_t i=0;i<entries.size();++i) {
        if(!entries[i].folder || _stricmp(entries[i].name.c_str(),SyncFolder)) continue;
        std::string folder=o.xboxFolder+"/"+entries[i].name;
        int launcher=RefreshRemote(ftp,folder+"/default.xex",Launcher);
        int boot=Boot.empty() ? 0 : RefreshRemote(ftp,folder+"/boot.xex",Boot);
        if(launcher<0 || boot<0) XboxLog(console,"couldn't update %s: %s",folder.c_str(),ftp.Error());
        else if(launcher || boot) {
            XboxLog(console,"updated %s to this build.",folder.c_str());
            XboxEvent(console,EventGood,"NetISO Sync updated to this version");
        }
        return;
    }
}

std::string Count(int n, const char* one, const char* many) {
    char text[64]; _snprintf_s(text,sizeof(text),_TRUNCATE,"%d %s",n,n==1 ? one : many);
    return text;
}

// What a game folder's install.ini says (see shared/library.h): a disc whose
// game has an install disc here names it and its packages; any other game
// needs none, so an install.ini left from an install disc that is gone is
// emptied.
void InstallFor(const char* iso, InstallNeed& need) {
    std::lock_guard<std::mutex> hold(GamesListLock);
    const IsoFile* game=NULL;
    for(size_t i=0;i<GamesList.size() && !game;++i) if(!_stricmp(GamesList[i].name.c_str(),iso)) game=&GamesList[i];
    if(!game) return;
    need.known=true;
    const IsoFile* install=NULL;
    for(size_t i=0;i<GamesList.size() && !install && !game->installDisc.empty();++i) if(GamesList[i].name==game->installDisc) install=&GamesList[i];
    if(!install) return;
    _snprintf_s(need.iso,sizeof(need.iso),_TRUNCATE,"%s",install->name.c_str());
    std::string lines;
    int n=0;
    for(size_t i=0;i<install->packages.size();++i) {
        if(install->packages[i].titleId!=game->titleId) continue;  // Only what this game needs.
        char line[IsvrNameBytes+64];
        _snprintf_s(line,sizeof(line),_TRUNCATE,"package_%d=%s|%llu\r\n",++n,install->packages[i].path.c_str(),
                    (unsigned long long)install->packages[i].size);
        if(lines.size()+strlen(line)>=sizeof(need.packages)) break;
        lines+=line;
    }
    memcpy(need.packages,lines.c_str(),lines.size()+1);
}

// The games installed on the console being pushed to, by Title ID and disc,
// with the console's path to each, and its game folders as Sync tells them
// (all under SyncLock). PushSkip: installed games get no game folder.
std::map<std::pair<DWORD,int>,std::string> PushInstalled;
std::map<std::string,std::string> PushTiles;
bool PushSkip=true;

// What the disc map says a disc is, and an original Xbox game's emulator
// (see xefu.h), for its game folder's netiso.ini.
void RoleFor(const char* iso, DiscRoleInfo& info) {
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i) {
        const IsoFile& g=GamesList[i];
        if(_stricmp(g.name.c_str(),iso)) continue;
        info.known=true;
        _snprintf_s(info.role,sizeof(info.role),_TRUNCATE,"%s",g.role.c_str());
        _snprintf_s(info.label,sizeof(info.label),_TRUNCATE,"%s",g.roleLabel.c_str());
        _snprintf_s(info.xefu,sizeof(info.xefu),_TRUNCATE,"%s",g.xefu.c_str());
        std::map<std::pair<DWORD,int>,std::string>::const_iterator local=g.titleId ? PushInstalled.find(std::make_pair(g.titleId,g.disc)) : PushInstalled.end();
        if(local!=PushInstalled.end()) _snprintf_s(info.local,sizeof(info.local),_TRUNCATE,"%s",local->second.c_str());
        return;
    }
}

// "/Hdd1/Games/Halo 3/default.xex" -> "Hdd1:\Games\Halo 3\default.xex", as the launcher takes it.
std::string ConsolePath(const std::string& ftpPath) {
    size_t slash=ftpPath.find('/',1);
    if(ftpPath.empty() || ftpPath[0]!='/' || slash==std::string::npos) return std::string();
    std::string out=ftpPath.substr(1,slash-1)+":"+ftpPath.substr(slash);
    for(size_t i=0;i<out.size();++i) if(out[i]=='/') out[i]='\\';
    return out;
}

// How the console being pushed to gets each game (see TileChoice), under SyncLock.
Options PushOptions;
TileChoice PushChoice;
bool PushChosen;
// The games left out of the push's game folders since they're installed,
// and since they're Games on Demand tiles or none.
int PushLeftInstalled, PushLeftOther, PushWantGod;
std::vector<std::pair<std::string,std::string> > PushGodTiles;  // Listed name, game folder in GodHome.
// An original Xbox game has no Xbox 360 package to be: it keeps its folder.
std::string PushMode(const char* iso) {
    std::string mode=TileModeOf(PushOptions,PushChosen ? &PushChoice : NULL,iso);
    if(mode!=TileGod) return mode;
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i) if(!_stricmp(GamesList[i].name.c_str(),iso)) return GamesList[i].xbe ? std::string(TileFolder) : mode;
    return mode;
}

// Whether the console gets a game folder for a disc: not when the same game
// (Title ID and disc) is installed on it, unless installed games keep theirs.
bool WantedFor(const char* iso) {
    if(PushInstalled.empty() || !PushSkip) return true;
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i)
        if(!_stricmp(GamesList[i].name.c_str(),iso)) return !GamesList[i].titleId || !PushInstalled.count(std::make_pair(GamesList[i].titleId,GamesList[i].disc));
    return true;
}
void PlacedAt(const char* iso, const char* folder) { PushTiles[Lower(iso)]=folder; }
// The game folders in xboxFolder: the games that get one, and aren't installed.
bool WantedFolder(const char* iso) {
    if(!WantedFor(iso)) { ++PushLeftInstalled; return false; }
    std::string mode=PushMode(iso);
    if(mode==TileGod) ++PushWantGod;
    if(mode!=TileFolder) { ++PushLeftOther; return false; }
    return true;
}
// Those in GodHome, of the Games on Demand tiles.
bool WantedGod(const char* iso) { return WantedFor(iso) && PushMode(iso)==TileGod; }
void PlacedGod(const char* iso, const char* folder) { PushGodTiles.push_back(std::make_pair(std::string(iso),std::string(folder))); }

// Games on Demand tiles ----------------------------------------------------------
//
// A game a console gets as Games on Demand (TileGod) has its game folder, made
// by Sync as every game folder is, in GodHome, where Aurora doesn't look, and
// a package in <drive>/Content/0000000000000000/<Title ID>/00007000 that holds
// two files: default.xex, the game's tile launcher, and netiso.ini, whose
// tile= names that game folder. The console takes the package for the game
// installed, so its own menu lists it as well as Aurora, by the name, Title ID
// and Media ID in its header. Started, the tile launcher (launcher/tile.cpp)
// starts the game folder's default.xex, and from there it goes as a tile in
// Aurora does: the plugin sees the tile's start, the helper mounts the disc
// from this server. The package is a few hundred KB; its header's name
// (GodTileName) tells it from a real copy of the game.

std::string FtpDrive(const std::string& path) {
    size_t slash=path.find('/',1);
    return slash==std::string::npos ? path : path.substr(0,slash);
}
std::string GodHome(const Options& o) { return FtpDrive(o.xboxFolder)+"/NetDisc360/GOD"; }
std::string GodContent(const Options& o) { return FtpDrive(o.xboxFolder)+"/Content/0000000000000000"; }

// The storage Sync writes through, keeping the default.xex last read or
// written in each folder, so a Games on Demand tile is made from its game
// folder's launcher without reading it again.
class KeptLaunchers : public Storage {
public:
    explicit KeptLaunchers(Storage& inner) : inner_(inner) {}
    int ListFolders(const char* root, char names[][FolderNameMax + 1], int capacity) { return inner_.ListFolders(root,names,capacity); }
    bool ReadFile(const char* path, unsigned char* data, DWORD capacity, DWORD& size) {
        bool ok=inner_.ReadFile(path,data,capacity,size);
        if(ok) Keep(path,data,size);
        return ok;
    }
    bool Missing() { return inner_.Missing(); }
    bool WriteFile(const char* path, const void* data, DWORD size) {
        bool ok=inner_.WriteFile(path,data,size);
        if(ok) Keep(path,static_cast<const unsigned char*>(data),size);
        return ok;
    }
    bool MakeFolder(const char* path) { return inner_.MakeFolder(path); }
    bool RemoveGame(const char* folder) { return inner_.RemoveGame(folder); }
    int RemoveFile(const char* path) { return inner_.RemoveFile(path); }
    unsigned long LastError() { return inner_.LastError(); }
    std::map<std::string,std::vector<unsigned char> > launchers;  // By folder (lower case).
private:
    void Keep(const char* path, const unsigned char* data, DWORD size) {
        std::string p(path);
        size_t slash=p.find_last_of('/');
        if(slash!=std::string::npos && Lower(p.substr(slash+1))=="default.xex") launchers[Lower(p.substr(0,slash))].assign(data,data+size);
    }
    Storage& inner_;
};

bool MakeFolders(FtpClient& ftp, const std::string& path, size_t from, std::string& error);
bool DeleteTree(FtpClient& ftp, const std::string& folder, int depth, std::string& error);
std::string ConsolePath(const std::string& ftpPath);
std::string SizeText(U64 n);

// What the Xbox home shows of a Games on Demand package, a tile's (see
// GodTiles) or a game copied there (CopyGame): its header's name and icon.
// The name is the display name in the header of the game's own Games on
// Demand package here, if it is one, else Aurora's for the title (the game's
// own, as Aurora lists its folder tile or package), else XboxUnity's, else
// the ISO's without its release tags. The icon is the one in that header,
// else Microsoft's (the title's marketplace tile on download.xbox.com, else
// its icon on image.xboxlive.com: 64x64 PNGs, there while XboxUnity has its
// outages), else XboxUnity's, the one Aurora shows. What the sites said is
// kept in memory and next to the settings (Art\<Title ID>\art.ini and
// icon.png), so a restart doesn't ask again, and an icon or name once found
// stays while the sites are down. A title no site had an icon for (or
// XboxUnity a name for) is asked about again after ArtNoneSeconds; a site
// that couldn't be reached is left alone for GodArtRetrySeconds.
//
// nameSure and iconSure: whether the name and icon are what the sources
// said. False when a source that might have given one didn't answer (it's
// down, or left alone for now): a package on the console then keeps its own
// (see KeepTileArt), as XboxUnity's outages took the icons off the tiles.
// wantIcon, wantName: a site would have been asked for the icon, or the
// name, but GodArtFor was told to stay off the network (a push asks later,
// see LookUpWantedArt). named: the name is a source's (the header's,
// Aurora's or XboxUnity's), not the listed name made friendly.
struct GodArt {
    std::string name; std::vector<unsigned char> icon;
    bool nameSure, iconSure, wantIcon, wantName, named;
    GodArt() : nameSure(true), iconSure(true), wantIcon(false), wantName(false), named(false) {}
};
// What a push wanted from the sites for a title (by Title ID): its listed
// name, and whether its icon, its name or both.
struct WantedArt {
    std::string listed; bool icon, name;
    WantedArt() : icon(false), name(false) {}
};
typedef std::map<DWORD,WantedArt> ArtWants;
void WantArt(ArtWants& wants, DWORD titleId, const std::string& listed, const GodArt& art) {
    if(!art.wantIcon && !art.wantName) return;
    WantedArt& w=wants[titleId];
    if(w.listed.empty()) w.listed=listed;
    w.icon=w.icon || art.wantIcon;
    w.name=w.name || art.wantName;
}
// What the sites said of a title: XboxUnity's name (empty: it has none) and
// the icon one of them had (empty: none had), each with when (time(); 0: not yet).
struct ArtAnswer {
    std::string name; std::vector<unsigned char> icon;
    long long namedAt, iconAt;
    ArtAnswer() : namedAt(0), iconAt(0) {}
};
std::mutex GodArtLock;
std::map<DWORD,ArtAnswer> ArtAnswers;         // By Title ID, from disk the first time (KnownArt).
std::map<DWORD,std::string> AuroraTitles;     // Aurora's names, from consoles' content.db.
std::map<std::string,time_t> ArtSiteDownAt;   // By site: when it last couldn't be reached.
const double GodArtRetrySeconds=600, ArtNoneSeconds=7*24*3600;
extern const char AuroraContentDb[];

// A PNG that a package header's thumbnail (0x4000 bytes) holds.
bool FitsGodHeader(const std::string& png) { return png.size()>8 && png.size()<=0x4000 && !memcmp(png.data(),"\x89PNG\r\n\x1a\n",8); }

std::string ArtFolder(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"Art"; }

// ArtAnswers' entry for titleId, read from disk the first time; under GodArtLock.
// art.ini says when an icon was found (icon=, in icon.png) or when every site
// said there's none (noicon=). An icon.png that's gone or can't be read is
// no answer at all, never "none": the sites are asked again, and while
// they're down a tile keeps the icon it has (see KeepTileArt).
ArtAnswer& KnownArt(const Options& o, DWORD titleId) {
    std::map<DWORD,ArtAnswer>::iterator known=ArtAnswers.find(titleId);
    if(known!=ArtAnswers.end()) return known->second;
    ArtAnswer& a=ArtAnswers[titleId];
    std::string folder=ArtFolder(o)+"/"+Hex8(titleId), png;
    config::File kept;
    if(ArtFolder(o).empty() || !kept.Load(folder+"/art.ini")) return a;
    a.name=kept.Get("name"); a.namedAt=kept.Number("named",0);
    long long found=kept.Number("icon",0), none=kept.Number("noicon",0);
    if(found && config::ReadFile(folder+"/icon.png",png,0x4000) && FitsGodHeader(png)) { a.icon.assign(png.begin(),png.end()); a.iconAt=found; }
    else if(!found) a.iconAt=none;
    return a;
}

// Keeps a, what the sites said of titleId, on disk; under GodArtLock.
void KeepArt(const Options& o, DWORD titleId, const ArtAnswer& a) {
    std::string root=ArtFolder(o), folder=root+"/"+Hex8(titleId);
    if(root.empty()) return;
    config::MakeFolder(root); config::MakeFolder(folder);
    bool kept=true;
    if(!a.icon.empty()) kept=config::WriteFile(folder+"/icon.png",std::string(a.icon.begin(),a.icon.end()),false);
    else if(a.iconAt) config::RemoveFile(folder+"/icon.png");  // None now: not one an older answer left.
    config::File file;
    if(a.namedAt) { file.Set("name",a.name); file.Set("named",std::to_string(a.namedAt)); }
    if(a.iconAt && kept) file.Set(a.icon.empty() ? "noicon" : "icon",std::to_string(a.iconAt));
    if(!file.Save(folder+"/art.ini") || !kept) Log("Couldn't keep the name and icon of %s in %s.",Hex8(titleId).c_str(),folder.c_str());
}

// Whether a site may be asked: not for GodArtRetrySeconds after it couldn't be reached.
bool ArtSiteUp(const std::string& site) {
    std::lock_guard<std::mutex> hold(GodArtLock);
    std::map<std::string,time_t>::const_iterator down=ArtSiteDownAt.find(site);
    return down==ArtSiteDownAt.end() || difftime(time(NULL),down->second)>=GodArtRetrySeconds;
}
void ArtSiteAnswered(const std::string& site, bool answered) {
    std::lock_guard<std::mutex> hold(GodArtLock);
    if(answered) ArtSiteDownAt.erase(site);
    else ArtSiteDownAt[site]=time(NULL);
}

// Where a title's icon is asked for, in turn: each site's name and address.
// Options::xboxImages has Microsoft's two (or one for both, or none).
std::vector<std::pair<std::string,std::string> > IconSources(const Options& o, DWORD titleId) {
    std::vector<std::pair<std::string,std::string> > out;
    std::string tiles=o.xboxImages, icons=o.xboxImages;
    size_t cut=o.xboxImages.find(';');
    if(cut!=std::string::npos) { tiles=o.xboxImages.substr(0,cut); icons=o.xboxImages.substr(cut+1); }
    // The Title ID in lower case: download.xbox.com has no tile.png for one in upper case.
    std::string id=Lower(Hex8(titleId));
    if(!tiles.empty()) out.push_back(std::make_pair(std::string("download.xbox.com"),tiles+"/content/images/66acd000-77fe-1000-9115-d802"+id+"/1033/tile.png"));
    if(!icons.empty()) out.push_back(std::make_pair(std::string("image.xboxlive.com"),icons+"/global/t."+id+"/icon/0/8000"));
    if(!o.xboxUnity.empty()) out.push_back(std::make_pair(std::string("XboxUnity"),o.xboxUnity+"/Icon.php?tid="+Hex8(titleId)));
    return out;
}

// What a site said of a title's icon: IconFound (in icon); IconNone, as it
// has none that fits (it said 404, gave nothing, or a PNG too big for a
// header); IconUnclear, as it gave what isn't an icon at all (a page about
// an error), which says nothing of the title but that the site is there;
// IconDown, as it couldn't be asked.
enum IconAnswer { IconFound, IconNone, IconUnclear, IconDown };
IconAnswer AskIcon(const std::string& site, const std::string& url, std::vector<unsigned char>& icon) {
    std::string body, file, error;
    tu::Failure failure=tu::Fine;
    if(!tu::Get(url,body,1<<20,file,error,0,site,&failure)) {
        if(failure==tu::NotThere) return IconNone;
        Log("%s didn't answer for an icon (%s): %s",site.c_str(),url.c_str(),error.c_str());
        return IconDown;
    }
    if(FitsGodHeader(body)) { icon.assign(body.begin(),body.end()); return IconFound; }
    if(body.empty() || (body.size()>8 && !memcmp(body.data(),"\x89PNG\r\n\x1a\n",8))) return IconNone;
    Log("%s answered with what isn't an icon (%s).",site.c_str(),url.c_str());
    return IconUnclear;
}

// XboxUnity's name of a title (empty if it lists none); false if it couldn't be asked.
bool AskUnityName(const Options& o, DWORD titleId, std::string& name) {
    std::string body, file, error;
    web::Value v;
    if(!tu::Get(o.xboxUnity+"/TitleList.php?page=0&count=10&search="+Hex8(titleId)+"&sort=3&direction=1&category=0&filter=0",body,1<<20,file,error) ||
       !web::Parse(body,v) || v.type!=web::Value::Object) {
        Log("XboxUnity didn't answer for the name of %08X: %s",unsigned(titleId),error.empty() ? "its answer isn't a list of titles" : error.c_str());
        return false;
    }
    name.clear();
    const web::Value* items=v.Get("Items");
    for(size_t i=0;items && items->type==web::Value::Array && i<items->items.size() && name.empty();++i) {
        const web::Value* id=items->items[i].Get("TitleID");
        const web::Value* found=items->items[i].Get("Name");
        if(id && id->type==web::Value::String && !_stricmp(id->text.c_str(),Hex8(titleId).c_str()) && found && found->type==web::Value::String) name=found->text;
    }
    return true;
}

// The name and icon in the header of the game's own Games on Demand package
// here (the one listed as listed); the icon also from another of the title's.
void LibraryGodArt(DWORD titleId, const std::string& listed, std::string& name, std::vector<unsigned char>& icon) {
    std::string own, other;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size();++i) {
            const IsoFile& g=GamesList[i];
            if(g.kind!=DiscGod || g.titleId!=titleId) continue;
            if(!_stricmp(g.name.c_str(),listed.c_str())) own=g.path;
            else if(other.empty()) other=g.path;
        }
    }
    std::string ownName, otherName;
    std::vector<unsigned char> otherIcon;
    if(!own.empty()) GodHeaderArt(own,ownName,icon);
    if(icon.empty() && !other.empty() && GodHeaderArt(other,otherName,otherIcon)) icon=otherIcon;
    name=ownName;
}

// The name and icon a package of titleId gets; listed is the game's listed
// name. Without named, the icon alone (no site is asked for a name). Without
// online, no site is asked at all (a push, which holds the console's FTP
// while it runs): the art cache, the library's own package and Aurora's
// names only, and wantIcon and wantName say what a site would have been asked for.
GodArt GodArtFor(const Options& o, DWORD titleId, const std::string& listed, bool named = true, bool online = true) {
    GodArt art;
    std::string own, aurora;
    LibraryGodArt(titleId,listed,own,art.icon);
    ArtAnswer known;
    {
        std::lock_guard<std::mutex> hold(GodArtLock);
        known=KnownArt(o,titleId);
        std::map<DWORD,std::string>::const_iterator a=AuroraTitles.find(titleId);
        if(a!=AuroraTitles.end()) aurora=a->second;
    }
    long long now=(long long)time(NULL);
    bool newIcon=false, newName=false;
    if(art.icon.empty() && !known.icon.empty()) art.icon=known.icon;
    else if(art.icon.empty() && !(known.iconAt && now-known.iconAt<(long long)ArtNoneSeconds)) {
        std::vector<std::pair<std::string,std::string> > sources=IconSources(o,titleId);
        bool asked=false;
        for(size_t i=0;i<sources.size() && art.icon.empty();++i) {
            const std::string& site=sources[i].first;
            if(!ArtSiteUp(site) || !ArtSiteUp(site+" icons")) { art.iconSure=false; continue; }
            if(!online) { art.iconSure=false; art.wantIcon=true; break; }
            IconAnswer answer=AskIcon(site,sources[i].second,art.icon);
            // A site that gave a page that isn't an icon (an error page, a
            // captive portal's) is there, but left alone for icons only, as
            // XboxUnity's names come from it too.
            ArtSiteAnswered(site,answer!=IconDown);
            ArtSiteAnswered(site+" icons",answer!=IconUnclear && answer!=IconDown);
            if(answer==IconFound || answer==IconNone) asked=true;
            else art.iconSure=false;
        }
        // Kept once found, or once every site said it has none.
        if(!art.icon.empty()) art.iconSure=true;
        if(!art.icon.empty() || (asked && art.iconSure)) { known.icon=art.icon; known.iconAt=now; newIcon=true; }
    }
    if(!named) {}  // The icon alone.
    else if(!own.empty()) art.name=own;
    else if(!aurora.empty()) art.name=aurora;
    else if(o.xboxUnity.empty() || (known.namedAt && (!known.name.empty() || now-known.namedAt<(long long)ArtNoneSeconds))) art.name=known.name;
    else {
        std::string name;
        bool up=ArtSiteUp("XboxUnity"), answered=false;
        if(up && !online) art.wantName=true;
        else if(up) { answered=AskUnityName(o,titleId,name); ArtSiteAnswered("XboxUnity",answered); }
        if(answered) { known.name=name; known.namedAt=now; newName=true; }
        else art.nameSure=false;
        art.name=known.name;
    }
    art.named=!art.name.empty();
    if(newIcon || newName) {
        std::lock_guard<std::mutex> hold(GodArtLock);
        ArtAnswer& kept=KnownArt(o,titleId);
        if(newIcon) { kept.icon=known.icon; kept.iconAt=known.iconAt; }
        if(newName) { kept.name=known.name; kept.namedAt=known.namedAt; }
        KeepArt(o,titleId,kept);
    }
    if(named && art.name.empty()) { char friendly[512]; FriendlyGameName(listed.c_str(),friendly,sizeof(friendly)); art.name=config::ToUtf8(friendly); }
    return art;
}

// For the icon and name no source answered for (see GodArt), those of the
// tile's header on the console (at header; there: the packages it has), so
// a site that's down never takes them off the Xbox home. False if that
// header couldn't be read: the tile is then left as it is for now.
bool KeepTileArt(FtpClient& ftp, const std::string& header, const std::set<std::string>& there, GodArt& art) {
    std::vector<unsigned char> head, icon;
    std::string name;
    if((art.iconSure && art.nameSure) || !there.count(Lower(header))) return true;
    if(!ftp.RetrieveHead(header.c_str(),head,GodArtBytes)) return false;
    if(!GodHeaderArt(head.data(),head.size(),name,icon)) return true;  // Not a package's header: nothing to keep.
    if(!art.iconSure && art.icon.empty()) art.icon=icon;
    if(!art.nameSure && !name.empty()) art.name=name;
    return true;
}

// Reads Aurora's names of the titles on the console from its content.db, for
// GodArtFor. Not those of NetDisc360's own packages, whose name may be the
// one their header gave (and an older build's was the ISO's).
void ReadAuroraTitles(FtpClient& ftp, const Options& o) {
    std::vector<unsigned char> db;
    std::vector<AuroraItem> items;
    std::string why;
    if(!ftp.Retrieve((o.aurora+AuroraContentDb).c_str(),db,size_t(256)<<20) || !ReadAuroraItems(db,items,why)) return;
    std::map<DWORD,std::string> found;
    for(size_t i=0;i<items.size();++i) {
        const AuroraItem& item=items[i];
        if(!item.titleId || item.titleName.empty() || found.count(item.titleId)) continue;
        std::string directory=item.directory;
        while(!directory.empty() && (directory[directory.size()-1]=='\\' || directory[directory.size()-1]=='/')) directory.erase(directory.size()-1);
        size_t slash=directory.find_last_of("\\/");
        if(IsGodTileName(slash==std::string::npos ? directory : directory.substr(slash+1))) continue;
        found[item.titleId]=item.titleName;
    }
    std::lock_guard<std::mutex> hold(GodArtLock);
    for(std::map<DWORD,std::string>::const_iterator i=found.begin();i!=found.end();++i) AuroraTitles[i->first]=i->second;
}

// Makes the package of a game folder's tile (its default.xex) in god.
bool MakeGodTile(const std::vector<unsigned char>& xex, const std::string& folder, const std::string& title,
                 const std::vector<unsigned char>& icon, IsoReader& reader, GodPackage& god, std::string& error) {
    DWORD titleId=0, mediaId=0; int disc=0;
    if(xex.size()<24 || !XexIds(&xex[0],DWORD(xex.size()),titleId,mediaId,disc) || !titleId) { error="its default.xex has no Title ID"; return false; }
    god.SetIcon(icon);
    std::string ini="; Written by NetDisc360: this Games on Demand package starts the game folder named here.\r\ntile="+ConsolePath(folder)+"\r\n";
    std::vector<std::pair<std::string,std::vector<unsigned char> > > files;
    files.push_back(std::make_pair(std::string("default.xex"),xex));
    files.push_back(std::make_pair(std::string("netiso.ini"),std::vector<unsigned char>(ini.begin(),ini.end())));
    if(!reader.Open(files)) { error=reader.Note(); return false; }
    if(!god.Make(reader,title,[](U64, U64) { return true; },error)) return false;
    god.SetName(GodTileName(mediaId,disc));
    return true;
}

// Brings the console's Games on Demand tiles in line with the game folders
// Sync put in GodHome (tiles: listed name, folder): a package that isn't
// there as made here is written, its Data file first and its header last, so
// a package cut short is never listed; NetDisc360's packages (had) of games
// without a folder there are deleted. changed counts both; false if any
// couldn't be, which the next push tries again. Their icons and names come
// from what's known here (see GodArtFor's online); those a site would have
// to be asked for go in wants.
bool GodTiles(const Console& console, FtpClient& ftp, const Options& o, const std::vector<std::pair<std::string,std::string> >& tiles,
              const std::map<std::string,std::vector<unsigned char> >& launchers, const std::vector<InstalledGame>& had, int& changed, ArtWants& wants) {
    changed=0;
    bool ok=true;
    std::string content=GodContent(o);
    std::set<std::string> keep, there;
    for(size_t i=0;i<had.size();++i) there.insert(Lower(had[i].path));
    if(!tiles.empty()) ReadAuroraTitles(ftp,o);
    for(size_t i=0;i<tiles.size();++i) {
        std::string folder=GodHome(o)+"/"+tiles[i].second;
        std::map<std::string,std::vector<unsigned char> >::const_iterator kept=launchers.find(Lower(folder));
        std::vector<unsigned char> xex;
        if(kept!=launchers.end()) xex=kept->second;
        else if(!ftp.Retrieve((folder+"/default.xex").c_str(),xex,size_t(16)<<20)) {
            XboxLog(console,"couldn't read %s/default.xex for its Games on Demand tile: %s",folder.c_str(),ftp.Error());
            ok=false; continue;
        }
        DWORD titleId=0, mediaId=0; int disc=0;
        GodArt art;
        if(xex.size()>=24 && XexIds(&xex[0],DWORD(xex.size()),titleId,mediaId,disc) && titleId) {
            art=GodArtFor(o,titleId,tiles[i].first,true,false);
            WantArt(wants,titleId,tiles[i].first,art);
            // Each disc of a set its own name, as the Xbox home lists each.
            DWORD info=ExecutionInfoOffset(&xex[0],DWORD(xex.size()));
            std::string number="disc "+std::to_string(disc);
            if(info && info+ExecutionInfoSize<=xex.size() && xex[info+19]>1 && disc>0 && Lower(art.name).find(number)==std::string::npos)
                art.name+=" (Disc "+std::to_string(disc)+")";
            std::string tile=content+"/"+Hex8(titleId)+"/00007000/"+GodTileName(mediaId,disc);
            if(!KeepTileArt(ftp,tile,there,art)) {
                // Written now, it would lose the icon or name it has: kept as it is, and looked at again soon.
                XboxLog(console,"left the Games on Demand tile of %s as it is: its header %s couldn't be read for its icon and name: %s",
                        WithoutIso(tiles[i].first).c_str(),tile.c_str(),ftp.Error());
                keep.insert(Lower(tile));
                ok=false; continue;
            }
        }
        IsoReader reader; GodPackage god; std::string error;
        if(!MakeGodTile(xex,folder,art.name,art.icon,reader,god,error)) {
            XboxLog(console,"couldn't make the Games on Demand tile of %s: %s.",tiles[i].first.c_str(),error.c_str());
            ok=false; continue;
        }
        std::string packages=content+"/"+Hex8(god.TitleId())+"/00007000", header=packages+"/"+god.Name(), data=header+".data";
        keep.insert(Lower(header));
        // As made here: its header's start, whose digest covers the rest of
        // it and so the hashes of the Data file, is the same.
        std::vector<unsigned char> head;
        size_t compare=std::min(god.Header().size(),size_t(0x400));
        if(there.count(Lower(header)) && ftp.RetrieveHead(header.c_str(),head,compare) && head.size()==compare && !memcmp(&head[0],&god.Header()[0],compare)) continue;
        bool written=MakeFolders(ftp,data+"/",FtpDrive(o.xboxFolder).size(),error);
        for(int part=0;part<god.Parts() && written;++part) {
            char name[16]; _snprintf_s(name,sizeof(name),_TRUNCATE,"/Data%04d",part);
            written=ftp.StoreFrom((data+name).c_str(),god.PartSize(part),[&](U64 offset, unsigned char* bytes, DWORD length) { return god.Part(part,offset,bytes,length); },
                                  [](U64) { return true; });
            if(!written) error=ftp.Error();
        }
        if(written && !ftp.Store(header.c_str(),god.Header().data(),god.Header().size())) { written=false; error=ftp.Error(); }
        if(!written) { XboxLog(console,"couldn't write the Games on Demand tile of %s (%s): %s",tiles[i].first.c_str(),header.c_str(),error.c_str()); ok=false; continue; }
        XboxLog(console,"put %s in as Games on Demand (%s, %s), named \"%s\"%s, which starts %s.",WithoutIso(tiles[i].first).c_str(),header.c_str(),
                SizeText(god.Bytes()).c_str(),art.name.c_str(),art.icon.empty() ? " with no icon" : " with its icon",folder.c_str());
        ++changed;
    }
    for(size_t i=0;i<had.size();++i) {
        const std::string& header=had[i].path;
        if(keep.count(Lower(header))) continue;
        std::string error;
        bool gone=ftp.Delete(header.c_str()) || ftp.Missing();
        if(!gone) error=ftp.Error();
        std::string data=header+".data";
        if(gone && ftp.Enters(data.c_str())) gone=DeleteTree(ftp,data,0,error);
        std::string parent=header.substr(0,header.find_last_of('/'));
        std::vector<FtpEntry> left;
        if(gone && ftp.List(parent.c_str(),left) && left.empty()) ftp.RemoveFolder(parent.c_str());
        if(!gone) { XboxLog(console,"couldn't delete the Games on Demand tile %s: %s",header.c_str(),error.c_str()); ok=false; continue; }
        XboxLog(console,"deleted the Games on Demand tile %s: its game isn't one on this console any more.",header.c_str());
        ++changed;
    }
    return ok;
}

// Games copied to the console from here (CopyGame) before their icon could
// be found, as while XboxUnity was down, get it now: each installed Games on
// Demand package of a game here whose header is unsigned and has no picture
// (see GodHeaderIconBlank). Only the header is written again, as the Data
// files' hashes don't cover the icon; a signed package is never touched.
// Each header is read once while the server runs (again after a copy writes
// it), or until its icon is found.
std::mutex GodIconLock;
std::set<std::string> GodIconsRead;  // "<console address>|<header's FTP path in lower case>".
void ForgetGodIcon(const std::string& address, const std::string& header) {
    std::lock_guard<std::mutex> hold(GodIconLock);
    GodIconsRead.erase(address+"|"+Lower(header));
}

// Keeps original, the Games on Demand header at path on the console (at
// address) that is about to be written over, on this PC next to the art
// cache (Art\<Title ID>\<address>-<its name>.orig: each console's its own,
// as another's package of the game has the same name), so it can be put back
// by hand. False if it couldn't be; file is where it is (or was to be) kept,
// as Explorer shows it, or empty if there's nowhere to keep it (no --config).
bool KeepGodHeader(const Options& o, const std::string& address, const std::string& path, const std::vector<unsigned char>& original, std::string& file) {
    DWORD titleId=0, mediaId=0; int disc=0;
    std::string root=ArtFolder(o);
    file.clear();
    if(root.empty() || !GodIds(original.data(),DWORD(original.size()),titleId,mediaId,disc)) return false;
    std::string folder=root+"/"+Hex8(titleId);
    file=folder+"/"+address+"-"+path.substr(path.find_last_of('/')+1)+".orig";
    config::MakeFolder(root); config::MakeFolder(folder);
    bool kept=config::WriteFile(file,std::string(original.begin(),original.end()),false);
#ifdef _WIN32
    std::replace(file.begin(),file.end(),'/','\\');  // For the user to find.
#endif
    return kept;
}

// Writes header (with the icon put in) at path on the console (at address)
// over original, the header there, once original is kept on this PC (saved:
// see KeepGodHeader). One cut short (the connection dropped, the console was
// switched off) takes the game off the Xbox home, so original is put back
// then. False, with why in error, if header couldn't be written; lost too
// when original couldn't be put back either (see GodHeaderLost, also for
// remade). A header Copy to Xbox can't make again that couldn't be kept
// here isn't written at all, as only sending a whole game would undo a write
// cut short: error says what to do, and the next try writes it.
bool StoreGodHeader(FtpClient& ftp, const Options& o, const std::string& address, const std::string& path, const std::vector<unsigned char>& header,
                    const std::vector<unsigned char>& original, bool remade, std::string& error, bool& lost, std::string& saved) {
    lost=false;
    std::string file;
    bool kept=KeepGodHeader(o,address,path,original,file);
    saved=kept ? file : std::string();
    if(!kept && !file.empty() && !(remade && GodHeaderMadeHere(original))) {
        error="make room on this PC's drive, or let NetDisc360 write to "+file+": the console's header is kept there first, so it can be put back";
        return false;
    }
    if(ftp.Store(path.c_str(),header.data(),header.size())) return true;
    error=ftp.Error();
    lost=!ftp.Store(path.c_str(),original.data(),original.size());
    return false;
}
// What the user is told then, the game being gone from the Xbox home if the
// header at path was cut short. A package NetDisc360 made of the disc here
// (remade: Copy to Xbox makes that same package), Copy to Xbox makes again,
// and as only what's missing is sent, that's the header alone. Another's
// (iso2god's, or one of another disc of the game) it would send whole: its
// original header (saved) goes back instead.
std::string GodHeaderLost(const std::string& game, const std::vector<unsigned char>& original, bool remade, const std::string& saved, const std::string& path) {
    bool own=GodHeaderMadeHere(original);
    if(own && remade)
        return "Copy "+game+" to Xbox again if it's gone from the Xbox home: only what's missing is sent"+(saved.empty() ? std::string() : " (its old header is kept in "+saved+")");
    if(!saved.empty()) return "Put "+game+"'s old header back if it's gone from the Xbox home: copy "+saved+" to the console as "+path;
    return "Copy "+game+" to Xbox again if it's gone from the Xbox home: all of it is sent again"+(own ? "" : ", as another tool made the copy there");
}

// The icons are those known here (see GodArtFor's online); those a site would
// have to be asked for go in wants, and the header is read again next push.
int RepairGodIcons(const Console& console, FtpClient& ftp, const Options& o, const std::vector<InstalledGame>& installed, ArtWants& wants) {
    int repaired=0;
    for(size_t i=0;i<installed.size();++i) {
        const InstalledGame& g=installed[i];
        std::string key=std::string(console.text)+"|"+Lower(g.path), listed;
        std::set<DWORD> media;  // The Media IDs of the game's discs here.
        if(!g.god || !g.titleId) continue;
        { std::lock_guard<std::mutex> hold(GodIconLock); if(GodIconsRead.count(key)) continue; }
        {
            // The game here (the same disc, if it's here) it's a copy of.
            std::lock_guard<std::mutex> hold(GamesListLock);
            bool disc=false;
            for(size_t k=0;k<GamesList.size();++k) {
                if(GamesList[k].titleId!=g.titleId) continue;
                media.insert(GamesList[k].mediaId);
                if(!disc && (listed.empty() || GamesList[k].disc==g.disc)) listed=GamesList[k].name;
                disc=disc || GamesList[k].disc==g.disc;
            }
        }
        if(listed.empty()) continue;  // Not a game here: not this server's to change.
        // A byte more than a header has, so a larger file is read in part
        // (and left alone) instead of failing the read every push.
        std::vector<unsigned char> header, original;
        if(!ftp.RetrieveHead(g.path.c_str(),header,0xB001)) continue;
        GodArt art;
        bool blank=GodHeaderIconBlank(header);
        if(blank) art=GodArtFor(o,g.titleId,listed,false,false);
        WantArt(wants,g.titleId,listed,art);
        if(!blank || !art.icon.empty() || art.iconSure) { std::lock_guard<std::mutex> hold(GodIconLock); GodIconsRead.insert(key); }
        if(!blank || art.icon.empty()) continue;
        original=header;
        if(!GodHeaderPutIcon(header,art.icon)) continue;
        std::string game=WithoutIso(listed), error, saved;
        DWORD titleId=0, mediaId=0; int disc=0;
        bool lost=false, remade=GodIds(original.data(),DWORD(original.size()),titleId,mediaId,disc) && media.count(mediaId);
        if(!StoreGodHeader(ftp,o,console.text,g.path,header,original,remade,error,lost,saved)) {
            std::string advice=lost ? GodHeaderLost(game,original,remade,saved,g.path) : std::string();
            XboxLog(console,"couldn't put %s's icon in its Games on Demand header %s: %s%s",game.c_str(),g.path.c_str(),error.c_str(),
                    lost ? ("; nor could the header be put back as it was. "+advice+".").c_str() : " (it's as it was)");
            if(lost) XboxEvent(console,EventWarning,advice);
            std::lock_guard<std::mutex> hold(GodIconLock);
            GodIconsRead.erase(key);
            continue;
        }
        ++repaired;
        XboxLog(console,"put %s's icon in its Games on Demand header %s, which had none, so the Xbox home shows it.",game.c_str(),g.path.c_str());
        XboxEvent(console,EventGood,game+"'s icon is back on the Xbox home");
    }
    return repaired;
}

bool Push(Console& console, FtpClient& ftp, SyncResult& result, bool removeGone, const Options& o, const std::vector<InstalledGame>& installed,
          const std::vector<InstalledGame>& godPackages, ArtWants& wants) {
    std::vector<FtpEntry> entries;
    // A level at a time: Aurora's FTP makes no parent folders (/Hdd1/NetDisc360/Games on a console without NetDisc360).
    EnsureFolders(ftp,o.xboxFolder);
    if(!ftp.List(o.xboxFolder.c_str(),entries)) {
        XboxLog(console,"couldn't list %s: %s",o.xboxFolder.c_str(),ftp.Error());
        XboxEvent(console,EventWarning,"Couldn't open "+o.xboxFolder);
        return false;
    }
    RefreshSyncApp(console,ftp,entries,o);
    IsvrClient client(30);
    if(!client.Connect(htonl(0x7F000001),o.port,5) || !client.Ping()) { Log("Couldn't reach this server itself: %s",client.Error()); return false; }
    FtpStorage ftpStorage(ftp);
    KeptLaunchers storage(ftpStorage);
    bool ok, godOk=true;
    std::string reason;
    std::map<std::string,std::string> tiles, godFolders;
    std::vector<std::pair<std::string,std::string> > godTiles;
    SyncResult god;
    memset(&god,0,sizeof(god));
    int leftInstalled=0, leftOther=0;
    {
        std::lock_guard<std::mutex> hold(SyncLock);
        Pushing=&console; LastPushNote.clear();
        PushInstalled.clear();
        PushSkip=o.skipInstalled;
        for(size_t i=0;i<installed.size();++i) {
            std::string path=ConsolePath(installed[i].path);
            if(!path.empty()) PushInstalled.insert(std::make_pair(std::make_pair(installed[i].titleId,installed[i].disc),path));
        }
        PushOptions=o;
        {
            std::lock_guard<std::mutex> settings(SettingsLock);
            std::map<std::string,TileChoice>::const_iterator c=TileChoices.find(console.text);
            PushChosen=c!=TileChoices.end();
            PushChoice=PushChosen ? c->second : TileChoice();
        }
        PushLeftInstalled=PushLeftOther=PushWantGod=0;
        PushTiles.clear(); PushGodTiles.clear();
        // The helper they share goes in NetDisc360's own folder (Hdd1:\Apps\NetDisc360).
        std::string app=XboxAppFolder(o);
        ok=Sync(client,storage,o.xboxFolder.c_str(),Launcher.data(),DWORD(Launcher.size()),
                Boot.empty() ? NULL : Boot.data(),DWORD(Boot.size()),PushNote,result,removeGone,InstallFor,RoleFor,WantedFolder,PlacedAt,PushProgress,
                app.c_str());
        reason=LastPushNote;
        leftInstalled=PushLeftInstalled; leftOther=PushLeftOther;
        result.installed=leftInstalled;
        // The Games on Demand tiles' game folders, when the console has any
        // to have, or had: Sync takes those it should no longer have away.
        bool had=false;
        std::vector<FtpEntry> home;
        if(ok && !PushWantGod && ftp.Enters(GodHome(o).c_str()) && ftp.List(GodHome(o).c_str(),home))
            for(size_t i=0;i<home.size() && !had;++i) had=home[i].folder && _stricmp(home[i].name.c_str(),HelperFolder);
        if(ok && (PushWantGod || had || !godPackages.empty())) {
            std::string error;
            if(!MakeFolders(ftp,GodHome(o)+"/",FtpDrive(o.xboxFolder).size(),error)) { XboxLog(console,"%s",error.c_str()); godOk=false; }
            else godOk=Sync(client,storage,GodHome(o).c_str(),Launcher.data(),DWORD(Launcher.size()),
                            Boot.empty() ? NULL : Boot.data(),DWORD(Boot.size()),PushNote,god,removeGone,InstallFor,RoleFor,WantedGod,PlacedGod,PushProgress,
                            app.c_str());
            if(!godOk) XboxLog(console,"updating the Games on Demand tiles' game folders stopped: %s",LastPushNote.c_str());
        }
        console.pushTotal=0; console.pushDone=0;
        tiles.swap(PushTiles);
        godTiles.swap(PushGodTiles);
    }
    int godChanged=0;
    if(ok && godOk) godOk=GodTiles(console,ftp,o,godTiles,storage.launchers,godPackages,godChanged,wants);
    if(ok) RepairGodIcons(console,ftp,o,installed,wants);
    if(ok && godChanged) {
        std::string reply, content=GodContent(o);
        if(o.scan && ftp.Site(("INITIATESCAN "+content).c_str(),reply) && reply.find("Unable")==std::string::npos)
            XboxLog(console,"asked Aurora to scan %s, so it lists the Games on Demand tiles now.",content.c_str());
    }
    for(size_t i=0;i<godTiles.size();++i) godFolders[Lower(godTiles[i].first)]=GodHome(o)+"/"+godTiles[i].second;
    if(!godOk) ++result.failed;
    if(ok) {
        bool changed;
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            changed=console.tiles!=tiles || (godOk && console.godTiles!=godFolders);
            console.tiles.swap(tiles);
            if(godOk) console.godTiles.swap(godFolders);
        }
        if(changed) GamesChanged();
    }
    if(ok && (god.added || god.removed || godChanged))
        XboxLog(console,"Games on Demand tiles: %d game folder(s) added and %d removed in %s, %d package(s) written or deleted.",god.added,god.removed,GodHome(o).c_str(),godChanged);
    if(ok && leftOther-int(godTiles.size())>0)
        XboxLog(console,"%s get%s no tile: set so on the Consoles page.",Count(leftOther-int(godTiles.size()),"game","games").c_str(),leftOther-int(godTiles.size())==1 ? "s" : "");
    if(ok && result.failed) XboxLog(console,"game folders written: %d added, %d removed, %d kept (%d updated), %d skipped, %d file(s) failed; trying those again in %.0f s.",
                                    result.added,result.removed,result.kept,result.updated,result.skipped,result.failed,RetryFailedSeconds);
    else if(ok) XboxLog(console,"game folders up to date: %d added, %d removed, %d kept (%d updated), %d skipped.",result.added,result.removed,result.kept,result.updated,result.skipped);
    if(ok && result.installed) XboxLog(console,"%s installed on it get%s no game folder: Aurora lists the installed copy.",
                                       Count(result.installed,"game","games").c_str(),result.installed==1 ? "s" : "");
    if(ok && result.held && FoldersMissing) XboxLog(console,"%d game folder(s) have no game here; they stay until every game folder can be read again.",result.held);
    else if(ok && result.held) XboxLog(console,"%d game folder(s) have no game here yet; they're removed if that's still so %.0f s after the start or the last change of game folders.",result.held,o.removeWait);
    else if(!ok) {
        // The FTP error is the reason only when the connection went; else
        // it can be an old one Sync got past (a missing file it deleted).
        XboxLog(console,"updating the game folders stopped: %s",!ftp.Code() && ftp.Error()[0] ? ftp.Error() : !reason.empty() ? reason.c_str() : ftp.Error()[0] ? ftp.Error() : "see above");
        XboxEvent(console,EventWarning,"Updating the game folders stopped; the log says why",
                  std::string("Updating the game folders on ")+console.text+" stopped; the log says why");
    }
    // Launchers updated: game folders whose launcher was rewritten with this version.
    if(ok && (result.added || result.removed || result.updated)) {
        std::string change;
        if(result.added) change=Count(result.added,"game","games")+" added";
        if(result.removed) change+=(change.empty() ? "" : ", ")+Count(result.removed,"game","games")+" removed";
        if(result.updated) change+=(change.empty() ? "" : ", ")+Count(result.updated,"launcher","launchers")+" updated";
        XboxEvent(console,EventGood,change);
    }
    return ok;
}

// Asks Aurora to scan the game folder now, with FtpDll's SITE INITIATESCAN,
// so new games show up at once and Aurora looks them up online. A game its own
// scan finds while Aurora is starting never gets its name or art (see
// WatchLoop). False when Aurora didn't start one (its scanner may be busy).
bool StartScan(const Console& console, FtpClient& ftp, const Options& o) {
    std::string reply;
    bool ok=ftp.Site(("INITIATESCAN "+o.xboxFolder).c_str(),reply) && reply.find("Unable")==std::string::npos;
    if(ok) {
        XboxLog(console,"asked Aurora to scan %s, so it lists the changes now and downloads the new games' art.",o.xboxFolder.c_str());
        XboxEvent(console,EventInfo,"Aurora is looking up the new games",std::string("Aurora on ")+console.text+" is looking up the new games");
    }
    else XboxLog(console,"Aurora didn't start a scan: %s",reply.empty() ? ftp.Error() : reply.c_str());
    return ok;
}

// Tiles with no art ------------------------------------------------------------

// Aurora looks a game up online (its name, cover and background) only once,
// when a scan first adds its tile, and never tries again; a tile its own scan
// adds while Aurora is starting gets no lookup at all (see WatchLoop). Such a
// tile gets a fresh lookup when its folder is renamed and Aurora scans: Aurora
// drops the old tile, with its GameData folder, and adds the game as new
// (seen on the console with Banjo-Kazooie, 2026-10-17). That resets the
// tile's own Aurora data, which for these tiles is little more than the
// missing art.
//
// Which tiles have art is read from Aurora itself: its content database says
// which row is which game folder, and the row's GameData folder,
// <Title ID>_<row id>, holds its cover as GC<Title ID>.asset. Aurora keeps an
// empty one (the 2048-byte header alone) when the lookup found nothing.
const char AuroraContentDb[] = "/Data/Databases/content.db";
struct ArtlessTile { std::string folder, title; };

// Aurora's Directory for a game folder: the game folder's path without its
// drive, with backslashes ("\NetDisc360\Games\Halo 3" for /Hdd1/NetDisc360/Games/Halo 3).
std::string AuroraDirectory(const Options& o, const std::string& folder) {
    std::string path=o.xboxFolder;
    size_t drive=path.find('/',1);
    path=(drive==std::string::npos ? std::string() : path.substr(drive))+"/"+folder;
    std::replace(path.begin(),path.end(),'/','\\');
    return path;
}

bool PlaysNow(const Console& console) {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    return console.connections>0 && !console.mounted.empty() && !console.inAurora;
}

// Whether Aurora may be restarted on console now: never while this server
// works on it over FTP (writing game folders, scripts or title updates,
// reading logs or Aurora's databases), as that would cut the work off. own
// is the caller's own sessions, which are done. Why not, in why.
bool SafeToRestart(const Console& console, int own, std::string& why) {
    if(console.busy>own) { why="NetDisc360 is still working on it over FTP"; return false; }
    return true;
}
// SafeToRestart, waiting up to seconds for that work to end (a push of game
// folders takes a few seconds): for what the dashboard asks.
bool SafeSoon(const Console& console, double seconds, std::string& why) {
    for(double until=Now()+seconds;!SafeToRestart(console,0,why);Sleep(250)) if(Now()>=until) return false;
    return true;
}

// The game folders on the console whose tile in Aurora has no cover, and
// every folder there (for new names). False, with why in error, if Aurora
// couldn't be asked.
bool FindArtless(FtpClient& ftp, const Options& o, std::vector<FtpEntry>& folders, std::vector<ArtlessTile>& out, std::string& error) {
    out.clear();
    if(!ftp.List(o.xboxFolder.c_str(),folders)) { error=std::string("Couldn't open ")+o.xboxFolder+": "+ftp.Error(); return false; }
    std::vector<unsigned char> db;
    std::string dbPath=o.aurora+AuroraContentDb;
    if(!ftp.Retrieve(dbPath.c_str(),db,size_t(256)<<20)) { error="Couldn't read Aurora's "+dbPath+": "+ftp.Error(); return false; }
    std::vector<AuroraItem> items;
    std::string why;
    if(!ReadAuroraItems(db,items,why)) { error="Couldn't read Aurora's "+dbPath+": "+why; return false; }
    std::string root=o.aurora+GameDataFolder;
    std::vector<FtpEntry> data;
    if(!ftp.List(root.c_str(),data)) {
        if(ftp.Code()!=550) { error="Couldn't open "+root+": "+ftp.Error(); return false; }
        data.clear();  // No GameData folder: no game has art yet.
    }
    std::set<std::string> withData;
    for(size_t i=0;i<data.size();++i) if(data[i].folder) {
        std::string name=data[i].name;
        for(size_t k=0;k<name.size();++k) name[k]=char(toupper((unsigned char)name[k]));
        withData.insert(name);
    }
    for(size_t f=0;f<folders.size();++f) {
        const FtpEntry& folder=folders[f];
        // NetDisc360's helper has no tile, and NetISO Sync's art isn't Aurora's to find.
        if(!folder.folder || !_stricmp(folder.name.c_str(),HelperFolder) || !_stricmp(folder.name.c_str(),SyncFolder) || !_stricmp(folder.name.c_str(),WheelAppFolder)) continue;
        std::string directory=AuroraDirectory(o,folder.name);
        const AuroraItem* item=NULL;
        for(size_t i=0;i<items.size() && !item;++i) if(!_stricmp(items[i].directory.c_str(),directory.c_str())) item=&items[i];
        if(!item || !item->titleId) continue;  // Not in Aurora yet: its first scan looks it up.
        char id[24], cover[32];
        _snprintf_s(id,sizeof(id),_TRUNCATE,"%08X_%08X",item->titleId,unsigned(item->id));
        _snprintf_s(cover,sizeof(cover),_TRUNCATE,"GC%08X.asset",item->titleId);
        bool art=false;
        std::vector<FtpEntry> files;
        if(withData.count(id)) {
            if(!ftp.List((root+"/"+id).c_str(),files)) { error="Couldn't open "+root+"/"+id+": "+ftp.Error(); return false; }
            for(size_t i=0;i<files.size() && !art;++i) art=!files[i].folder && !_stricmp(files[i].name.c_str(),cover) && files[i].size>ArtPlaceholder;
        }
        if(art) continue;
        ArtlessTile tile; tile.folder=folder.name; tile.title=item->titleName.empty() ? folder.name : item->titleName;
        out.push_back(tile);
    }
    return true;
}

// Renames each of the tiles' folders (all when only is empty, else those
// named in it) and asks Aurora to scan, so it looks them up again. The new
// name is the one Sync would give the game's disc with the old name taken:
// the game's name with or without its tags, else with a number. Sync finds
// a folder by the disc in its netiso.ini, so it keeps the new name.
void RepairArt(const Console& console, FtpClient& ftp, const Options& o, std::vector<FtpEntry>& folders, const std::vector<ArtlessTile>& tiles,
               const std::set<std::string>& only, std::vector<std::pair<std::string,std::string> >& renamed, std::string& error) {
    std::lock_guard<std::mutex> hold(SyncLock);  // Not while Sync writes the folders.
    std::vector<std::string> used;
    for(size_t i=0;i<folders.size();++i) used.push_back(folders[i].name);
    for(size_t t=0;t<tiles.size();++t) {
        const std::string& old=tiles[t].folder;
        if(!only.empty() && !only.count(old)) continue;
        std::string base=o.xboxFolder+"/"+old;
        std::vector<unsigned char> ini;
        char iso[IsvrNameBytes]="";
        if(ftp.Retrieve((base+"/netiso.ini").c_str(),ini,IniMax)) {
            ini.push_back(0);
            IniValue((const char*)ini.data(),"iso",iso,sizeof(iso));
        } else if(!ftp.Missing()) { error=std::string("Couldn't read ")+base+"/netiso.ini: "+ftp.Error(); break; }
        if(!iso[0]) _snprintf_s(iso,sizeof(iso),_TRUNCATE,"%s.iso",old.c_str());
        std::vector<char> room((used.size()+1)*(FolderNameMax+1));
        char (*taken)[FolderNameMax+1]=reinterpret_cast<char(*)[FolderNameMax+1]>(room.data());
        int count=0;
        for(size_t i=0;i<used.size();++i) if(used[i].size()<=FolderNameMax) strcpy_s(taken[size_t(count++)],FolderNameMax+1,used[i].c_str());
        char name[FolderNameMax+1];
        FolderName(iso,taken,count,name);
        if(!ftp.Rename(base.c_str(),(o.xboxFolder+"/"+name).c_str())) { error="Couldn't rename "+base+": "+ftp.Error(); break; }
        XboxLog(console,"renamed %s to %s, so Aurora looks %s up again.",base.c_str(),name,tiles[t].title.c_str());
        used.push_back(name);
        renamed.push_back(std::make_pair(old,std::string(name)));
    }
    if(renamed.empty()) return;
    XboxEvent(console,EventInfo,"Fetching art again for "+Count(int(renamed.size()),"game","games"),
              std::string("Fetching art again for ")+Count(int(renamed.size()),"game","games")+" on "+console.text);
    if(!StartScan(console,ftp,o) && error.empty()) error="The folders were renamed, but Aurora didn't start a scan. Its next scan looks them up.";
}

// What a console's push thread knows about it.
struct PushState {
    std::string pushed;  // The games when its folders were last written.
    double nextProbe, probedAt, retryAt, scanAt, downSince, upSince, installedAt;
    int scanTries;
    bool attempted, reachable, toldDown, toldWaiting;
    std::atomic<bool> everPushed;
    std::atomic<bool> finished;  // --push-once: done with this console.
    InstalledGames installed;    // What was read of its installed games.
    std::string installedSeen;   // Their Title IDs and discs, as last logged.
    bool toldInstalled;          // Looking for them failed, and the log said so.
    bool installedChanged;       // What's installed changed since its folders were last written (see Console::recheck).
    bool restarted;              // Aurora was restarted for its filter once (see RefreshAuroraScripts).
    // That restart is due, since restartSince (Now()), and waits until
    // nothing else goes on with the console (see RestartWhenSafe).
    bool restartWanted;
    double restartSince;
    bool moveChecked;            // Its tiles in OldXboxFolder were looked for, and moved (MoveOldFolder).
    bool moveRestart;            // Tiles were moved, and Aurora is to restart once its scripts are written.
    bool movedRestarted;         // Aurora was restarted once its rows had followed (FinishMove).
    std::string followed;        // The NetISO.xex.txt address the log said it left alone (see FollowAddress).
    ArtWants artWants;           // What its push wanted from the icon sites, not asked for yet (see LookUpWantedArt).
    int artFound;                // How many of those asked for were found since its last push.
    PushState() : nextProbe(0), probedAt(0), retryAt(0), scanAt(0), downSince(0), upSince(0), installedAt(0), scanTries(0), artFound(0),
                  attempted(false), reachable(false), toldDown(false), toldWaiting(false), everPushed(false), finished(false),
                  toldInstalled(false), installedChanged(false), restarted(false), restartWanted(false), restartSince(0),
                  moveChecked(false), moveRestart(false), movedRestarted(false) {}
};

// Aurora's FTP server takes one upload at a time: two at once leave files
// the console can't read (TinyXbox360BackupManager found this). So a
// console's game folders and saves wait while a game or its content is
// copied there, and a copy waits for a push or a save upload that has
// started (see WaitForPush). marked: none was copying, so this one writes.
struct PushMark {
    DWORD address; bool marked;
    explicit PushMark(DWORD at);
    ~PushMark();
};
// The games installed on the console, for its push and the dashboard (see installed.h).
void LookInstalled(Console& console, PushState& s, FtpClient& ftp, const Options& o, std::vector<InstalledGame>& found, std::vector<InstalledGame>& godPackages) {
    std::string error;
    std::vector<std::string> skip;
    skip.push_back(o.xboxFolder); skip.push_back(GodHome(o));
    bool ok=s.installed.Find(ftp,InstalledFolders(o.installedFolders),skip,found,godPackages,error);
    if(!ok && !s.toldInstalled)
        XboxLog(console,"couldn't look for the games installed on it (%s); %s.",error.c_str(),
                found.empty() ? "until it can, its installed games get game folders too" : "going by what it found before");
    s.toldInstalled=!ok;
    std::string seen;
    for(size_t i=0;i<found.size();++i) seen+=Number(found[i].titleId)+"-"+Number(found[i].disc)+",";
    if(ok && seen!=s.installedSeen) {
        s.installedSeen=seen;
        XboxLog(console,"%s installed on it (in %s, or as Games on Demand).",Count(int(found.size()),"game is","games are").c_str(),o.installedFolders.c_str());
    }
    bool changed;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        changed=console.installed.size()!=found.size();
        for(size_t i=0;i<found.size() && !changed;++i) {
            const InstalledGame& a=console.installed[i], & b=found[i];
            changed=a.titleId!=b.titleId || a.disc!=b.disc || a.path!=b.path || a.god!=b.god;
        }
        console.installed=found;
        console.godPackages=godPackages;
    }
    if(changed) GamesChanged();
}

// The title updates the console's Aurora has, and which it applies, for the
// dashboard (see auroradb.h): its content.db and settings.db, never
// written. Read while the server talks to the console anyway (a push, or
// its return to Aurora), and before Start on all.
//
// A file is downloaded again only when its folder's listing shows a new
// size or time, once that listing is a minute old. The listing gives the
// time to the minute only, and a database changed in place keeps its size
// (a title update put to use in Aurora), so a change later in the minute a
// file was read shows no difference. Its copy counts as the one for that
// listing only when it was read StampSeconds after the listing was first
// seen, when that minute was over on the console; until then each look
// reads the file again.
const char AuroraDatabases[] = "/Data/Databases";
const double StampSeconds = 60;
void LookTitleUpdates(Console& console, FtpClient& ftp, const Options& o) {
    std::lock_guard<std::mutex> looking(console.updatesLock);
    std::string folder=o.aurora+AuroraDatabases, error;
    std::vector<FtpEntry> entries;
    // Entered first: a folder that isn't there keeps FtpDll's connection.
    if(!ftp.Enters(folder.c_str())) error=ftp.Code()/100==5 ? "Aurora has no "+folder+" folder" : "couldn't open "+folder+": "+ftp.Error();
    else if(!ftp.List(folder.c_str(),entries)) error="couldn't list "+folder+": "+ftp.Error();
    static const char* const names[2]={"content.db","settings.db"};
    const FtpEntry* files[2]={NULL,NULL};
    for(size_t i=0;i<entries.size();++i)
        for(int k=0;k<2;++k) if(!entries[i].folder && !_stricmp(entries[i].name.c_str(),names[k])) files[k]=&entries[i];
    if(error.empty() && !files[0]) error="Aurora's content.db isn't in "+folder;
    for(int k=0;k<2 && error.empty();++k) {
        // No settings.db: no update is in use.
        std::string now=files[k] ? Number((long long)files[k]->size)+"|"+files[k]->stamp : std::string("none");
        if(now==console.dbRead[k]) continue;
        if(now!=console.dbListed[k]) { console.dbListed[k]=now; console.dbListedAt[k]=Now(); }
        bool settled=!files[k] || Now()-console.dbListedAt[k]>=StampSeconds;
        console.dbRead[k].clear();
        std::vector<unsigned char> data;
        std::string path=folder+"/"+names[k], why;
        if(!files[k]) console.dbActive.clear();
        else if(!ftp.Retrieve(path.c_str(),data,size_t(256)<<20)) { error="couldn't read "+path+": "+ftp.Error(); break; }
        else if(!(k ? ReadActiveTitleUpdates(data,console.dbActive,why) : ReadTitleUpdates(data,console.dbUpdates,why))) { error="couldn't read "+path+": "+why; break; }
        if(settled) console.dbRead[k]=now;
    }
    std::vector<TitleUpdate> updates=console.dbUpdates;
    int active=0;
    for(size_t i=0;i<updates.size();++i) {
        updates[i].active=std::find(console.dbActive.begin(),console.dbActive.end(),updates[i].id)!=console.dbActive.end();
        active+=updates[i].active;
    }
    std::string told=error.empty() ? Count(int(updates.size()),"title update","title updates")+" in Aurora, "+Number(active)+" in use" : error;
    if(told!=console.toldUpdates) {
        if(error.empty()) XboxLog(console,"%s.",told.c_str());
        else XboxLog(console,"couldn't look at the title updates in Aurora: %s.",error.c_str());
        console.toldUpdates=told;
    }
    bool changed;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        console.titleUpdatesError=error;
        if(!error.empty()) return;
        changed=!console.titleUpdatesRead || console.titleUpdates.size()!=updates.size();
        for(size_t i=0;i<updates.size() && !changed;++i) {
            const TitleUpdate& a=console.titleUpdates[i], & b=updates[i];
            changed=a.id!=b.id || a.titleId!=b.titleId || a.mediaId!=b.mediaId || a.baseVersion!=b.baseVersion || a.version!=b.version ||
                    a.name!=b.name || a.file!=b.file || a.active!=b.active;
        }
        console.titleUpdates.swap(updates);
        console.titleUpdatesRead=(long long)time(NULL);
    }
    if(changed) GamesChanged();
}

// The title updates of consoles looked at now, each on a connection of its
// own and all at once, and waited for: for Start on all, and a party that
// starts, so they're compared as they are, whether or not game folders are
// written. Not on a console that's off or in a NetISO game, as Aurora's FTP
// server isn't there; what was read before stays.
void LookTitleUpdatesNow(const std::vector<Console*>& consoles, const Options& o, double timeoutSeconds) {
    std::vector<std::thread> looks;
    for(size_t i=0;i<consoles.size();++i) {
        Console* c=consoles[i];
        if(!c || c->offline) continue;
        { std::lock_guard<std::mutex> hold(ConsoleLock); if(c->connections>0 && !c->mounted.empty() && !c->inAurora) continue; }
        looks.push_back(std::thread([c,&o,timeoutSeconds]() {
            Busy busy(c);
            FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),timeoutSeconds);
            if(ftp.Open()) LookTitleUpdates(*c,ftp,o);
            ftp.Close();
        }));
    }
    for(size_t i=0;i<looks.size();++i) looks[i].join();
}

// Makes folder unless it's there (a failed MKD costs FtpDll's connection).
void EnsureFolder(FtpClient& ftp, const std::string& folder) {
    if(!ftp.Enters(folder.c_str()) && ftp.Code()/100==5) ftp.MakeFolder(folder.c_str());
}
// folder and the folders it is in, below its drive (/Hdd1/NetDisc360 for
// /Hdd1/NetDisc360/Games).
void EnsureFolders(FtpClient& ftp, const std::string& folder) {
    std::string unused;
    MakeFolders(ftp,folder+"/",FtpDrive(folder).size(),unused);
}

// Restarts Aurora on the console through its web server, if Aurora is what it shows.
bool RestartAurora(const Console& console, const Options& o, const char* why) {
    AuroraWeb aurora(console.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,5);
    if(!aurora.RestartAurora()) { XboxLog(console,"didn't restart Aurora %s: %s.",why,aurora.Error().c_str()); return false; }
    XboxLog(console,"restarted Aurora %s.",why);
    return true;
}

bool TuAuroraFollowUp(const Console& console, FtpClient& ftp, const Options& o);

// Aurora's cleanup script and "Hide PC games while NetDisc360 is off" filter
// (see aurora.h), and the marker the filter looks for, after a push. When the
// filter hides the PC games though this server runs (Aurora started while it
// didn't), Aurora is restarted, once, if it's on screen and restartAurora allows.
void RefreshAuroraScripts(Console& console, PushState& s, FtpClient& ftp, const Options& o) {
    std::vector<FtpEntry> entries;
    if(!ftp.List(o.xboxFolder.c_str(),entries)) return;
    std::vector<std::string> folders;
    for(size_t i=0;i<entries.size();++i) if(entries[i].folder) folders.push_back(entries[i].name);
    std::string helper=XboxAppFolder(o);
    EnsureFolders(ftp,helper);
    std::vector<FtpEntry> files;
    bool listed=ftp.List(helper.c_str(),files);
    // By the listing: a read of a file that isn't there can stall FtpDll's next one.
    bool marker=false, shown=false, moving=false;
    for(size_t i=0;i<files.size();++i) {
        if(!files[i].folder && !_stricmp(files[i].name.c_str(),OnlineMarker)) marker=true;
        if(!files[i].folder && !_stricmp(files[i].name.c_str(),ShownMarker)) shown=true;
        if(!files[i].folder && !_stricmp(files[i].name.c_str(),MoveMarker)) moving=true;
    }
    // Moved tiles whose rows in Aurora haven't followed yet: the scripts move them.
    std::string from=moving && DefaultLayout(o) ? std::string(OldXboxFolder) : std::string();
    std::string cleanup=CleanupScript(o.xboxFolder,folders,from,helper), online=OnlineScript(o.xboxFolder,helper,from,folders,o.tidyAurora);
    if(cleanup.empty() || online.empty()) return;  // Game folders at a drive's top: no script could tell them apart.
    std::string cleanupPath=o.aurora+CleanupScriptPath, onlinePath=o.aurora+OnlineScriptPath;
    if(!ftp.Enters(o.aurora.c_str())) return;  // GuardFilter tells about that.
    // The folders the scripts go in, from Aurora's own down.
    const char* const paths[]={CleanupScriptPath,OnlineScriptPath};
    for(int k=0;k<2;++k)
        for(size_t at=1;(at=std::string(paths[k]).find('/',at))!=std::string::npos;++at)
            EnsureFolder(ftp,o.aurora+std::string(paths[k]).substr(0,at));
    int written=RefreshRemote(ftp,cleanupPath,std::vector<unsigned char>(cleanup.begin(),cleanup.end()));
    if(written<0) XboxLog(console,"couldn't write %s: %s",cleanupPath.c_str(),ftp.Error());
    written=RefreshRemote(ftp,onlinePath,std::vector<unsigned char>(online.begin(),online.end()));
    if(written>0) XboxLog(console,"wrote Aurora's \"Hide PC games while NetDisc360 is off\" filter (%s). Restart Aurora, then pick it under Filters, User.",onlinePath.c_str());
    else if(written<0) XboxLog(console,"couldn't write %s: %s",onlinePath.c_str(),ftp.Error());
    if(!listed) return;
    if(!marker) {
        static const char text[]="NetDisc360 runs on the PC; it deletes this file when it quits.\r\n";
        if(!ftp.Store((helper+"/"+OnlineMarker).c_str(),text,sizeof(text)-1)) { XboxLog(console,"couldn't write %s/%s: %s",helper.c_str(),OnlineMarker,ftp.Error()); return; }
    }
    console.marked=true;
    if(TuAuroraFollowUp(console,ftp,o)) return;
    std::vector<unsigned char> state;
    if(!shown || s.restarted || !o.restartAurora || !ftp.Retrieve((helper+"/"+ShownMarker).c_str(),state,64)) return;
    if(std::string(state.begin(),state.end()).compare(0,7,"offline")) return;
    s.restarted=true;
    s.restartWanted=true;  // Once this push is done (see RestartWhenSafe).
    s.restartSince=Now();
}

// Aurora's restart for its filter (see RefreshAuroraScripts), once its scan
// was asked for and no other FTP work goes on with it; own as for
// SafeToRestart. One that can't be done for RestartWaitMost is dropped.
const double RestartWaitMost = 300;
void RestartWhenSafe(Console& console, PushState& s, const Options& o, int own) {
    if(s.scanTries) return;
    std::string why;
    if(!SafeToRestart(console,own,why)) {
        if(Now()-s.restartSince<RestartWaitMost) return;
        XboxLog(console,"didn't restart Aurora for its filter: %s.",why.c_str());
        s.restartWanted=false;
        return;
    }
    s.restartWanted=false;
    if(RestartAurora(console,o,"so its filter shows the PC games again")) XboxEvent(console,EventInfo,"Aurora restarted to show the PC games");
}

// Moves a console's tiles from OldXboxFolder, where servers before the
// NetDisc360 folders put them, to the Xbox folder, and NetDisc360's own files
// from its folder there (OldXboxFolder/NetDisc360) to XboxAppFolder. They're
// renamed over FTP on the same drive, so nothing is copied or sent again. A
// tile whose name is taken in the new folder (an older server put it back)
// goes if it holds nothing but the launcher's own files, as Sync removes
// one, else it stays; so does what isn't NetDisc360's (NetISO Sync). The
// old folders go only once they're empty.
// Aurora's rows follow the tiles at its next start (MoveLua, in the scripts
// RefreshAuroraScripts writes while MoveMarker is in XboxAppFolder), so the
// games keep their art, favourites and play history.
// The number of tiles moved; -1 if the old folder couldn't be read.
int MoveOldFolder(Console& console, FtpClient& ftp, const Options& o) {
    if(!ftp.Enters(OldXboxFolder)) return ftp.Code()/100==5 ? 0 : -1;  // Not there: nothing to move.
    std::vector<FtpEntry> old, here, appHere;
    std::string app=XboxAppFolder(o);
    EnsureFolders(ftp,o.xboxFolder); EnsureFolders(ftp,app);
    if(!ftp.List(OldXboxFolder,old) || !ftp.List(o.xboxFolder.c_str(),here) || !ftp.List(app.c_str(),appHere)) {
        XboxLog(console,"couldn't look at %s to move its games to %s: %s",OldXboxFolder,o.xboxFolder.c_str(),ftp.Error());
        return -1;
    }
    auto has=[](const std::vector<FtpEntry>& list, const std::string& name) {
        for(size_t i=0;i<list.size();++i) if(!_stricmp(list[i].name.c_str(),name.c_str())) return true;
        return false;
    };
    int moved=0, kept=0, failed=0, own=0, dropped=0;
    FtpStorage storage(ftp);
    for(size_t i=0;i<old.size();++i) {
        const FtpEntry& e=old[i];
        std::string from=std::string(OldXboxFolder)+"/"+e.name;
        if(e.folder && !_stricmp(e.name.c_str(),HelperFolder)) {
            std::vector<FtpEntry> files;
            if(!ftp.List(from.c_str(),files)) { ++failed; continue; }
            for(size_t k=0;k<files.size();++k) {
                std::string path=from+"/"+files[k].name;
                if(has(appHere,files[k].name)) {
                    // The new folder has its own already. The old helper goes, so no tile starts it.
                    if(!files[k].folder && !_stricmp(files[k].name.c_str(),HelperXex)) ftp.Delete(path.c_str());
                    continue;
                }
                if(ftp.Rename(path.c_str(),(app+"/"+files[k].name).c_str())) ++own;
                else XboxLog(console,"couldn't move %s to %s: %s",path.c_str(),app.c_str(),ftp.Error());
            }
            ftp.RemoveFolder(from.c_str());  // Only once it's empty.
            continue;
        }
        if(!e.folder || !_stricmp(e.name.c_str(),SyncFolder)) continue;
        if(has(here,e.name)) { if(storage.RemoveGame(from.c_str())) ++dropped; else ++kept; continue; }
        if(ftp.Rename(from.c_str(),(o.xboxFolder+"/"+e.name).c_str())) ++moved;
        else { ++failed; XboxLog(console,"couldn't move %s to %s: %s",from.c_str(),o.xboxFolder.c_str(),ftp.Error()); }
    }
    bool empty=ftp.RemoveFolder(OldXboxFolder);  // Only once it's empty.
    if(!moved && !own && !kept && !failed && !dropped) return 0;
    XboxLog(console,"moved %s from %s to %s%s%s%s%s%s.",Count(moved,"game folder","game folders").c_str(),OldXboxFolder,o.xboxFolder.c_str(),
            own ? (", and NetDisc360's own files to "+app).c_str() : "",
            dropped ? (" (removed "+Count(dropped,"older copy","older copies")+" of tiles the new folder has)").c_str() : "",
            kept ? (" ("+Count(kept,"folder","folders")+" left there: the same name is taken in the new folder)").c_str() : "",
            failed ? (" ("+Count(failed,"folder","folders")+" couldn't be moved)").c_str() : "",
            empty ? "; the old folder is gone" : "");
    if(moved) {
        static const char text[]="NetDisc360 moved its tiles here; Aurora's list follows them as it starts.\r\n";
        if(!ftp.Store((app+"/"+MoveMarker).c_str(),text,sizeof(text)-1))
            XboxLog(console,"couldn't write %s/%s, so Aurora's list may not follow the games: %s",app.c_str(),MoveMarker,ftp.Error());
        XboxEvent(console,EventGood,"Games moved to "+ConsolePath(o.xboxFolder),
                  "Games on "+std::string(console.text)+" moved to "+ConsolePath(o.xboxFolder));
    }
    return moved;
}

// What Aurora's scripts did with moved tiles (MovedMarker, see MoveLua). When
// rows moved, Aurora is restarted once more, so its list shows them in their
// new folder. MoveMarker goes once Aurora's list could be read, so the
// scripts stop moving; if it couldn't, the cleanup script can do it.
void FinishMove(Console& console, PushState& s, FtpClient& ftp, const Options& o) {
    std::string app=XboxAppFolder(o);
    std::vector<FtpEntry> files;
    if(!ftp.List(app.c_str(),files)) return;
    bool there=false;
    for(size_t i=0;i<files.size();++i) if(!files[i].folder && !_stricmp(files[i].name.c_str(),MovedMarker)) there=true;
    std::vector<unsigned char> data;
    if(!there || !ftp.Retrieve((app+"/"+MovedMarker).c_str(),data,256)) return;
    ftp.Delete((app+"/"+MovedMarker).c_str());
    std::string done(data.begin(),data.end());
    int rows=0, left=0, scanPath=0;
    if(sscanf(done.c_str(),"moved=%d left=%d scanpath=%d",&rows,&left,&scanPath)!=3) {
        XboxLog(console,"Aurora couldn't move its list to the games' new folder as it started (%s). Run Utilities, NetDisc360 Cleanup in Aurora to do it.",done.c_str());
        XboxEvent(console,EventWarning,"Run NetDisc360 Cleanup in Aurora's Utilities to finish moving the games");
        return;
    }
    ftp.Delete((app+"/"+MoveMarker).c_str());
    if(!rows && !scanPath) return;
    XboxLog(console,"Aurora's list follows the games to %s: %s moved%s%s.",o.xboxFolder.c_str(),Count(rows,"game","games").c_str(),
            scanPath ? ", and its scan path with them" : "",
            left ? (", "+Count(left,"game","games")+" stay on the list at their old place (Utilities, NetDisc360 Cleanup takes them off)").c_str() : "");
    if(s.movedRestarted || !o.restartAurora) return;
    s.movedRestarted=true;
    RestartAurora(console,o,"so its list shows the games in their new folder");
}

void FollowAddress(Console& console, PushState& s, FtpClient& ftp, const Options& o);

std::string TaskWhere(DWORD address);

void PushTo(Console& console, PushState& s, const std::string& state, bool settled, double startedAt) {
    if(s.finished) return;
    PushMark mark(console.address);
    if(!mark.marked) return;
    Options o=Current();
    if(s.restartWanted) RestartWhenSafe(console,s,o,0);
    bool pushDue=settled && (!s.everPushed || state!=s.pushed || s.installedChanged || (s.retryAt && Now()>=s.retryAt));
    bool scanDue=s.scanTries && Now()>=s.scanAt;
    // Back in Aurora, or Aurora (re)started (see Console::recheck), and every
    // installedEvery seconds besides: what's installed is looked at again
    // (listings only, see installed.h), so a game installed or deleted on the
    // console gets or loses its tile; back in Aurora also its title updates.
    bool timed=s.everPushed && o.installedEvery>0 && Now()>=s.installedAt+o.installedEvery;
    bool recheck=(console.recheck || timed) && s.everPushed && !pushDue && !o.pushOnce;
    bool online=o.pushOnce || !s.downSince || console.seenAt.load()/1000.0>=s.downSince || Now()-s.upSince>=o.onlineWait;
    if(!(pushDue || scanDue || recheck) || Now()<s.nextProbe || !(!s.reachable || online || scanDue || recheck)) return;
    // Not while it plays a game: Aurora's FTP server isn't there to write
    // to, and a push then failed file by file (seen on the console). It goes
    // on once AuroraLoop sees Aurora again.
    bool playing;
    { std::lock_guard<std::mutex> hold(ConsoleLock); playing=console.connections>0 && !console.mounted.empty() && !console.inAurora; }
    if(playing && !o.pushOnce) return;
    // Nor while it shows the party wheel: the FTP server answering then is
    // the wheel app's, for guest profiles only (party/ftp.h).
    if(ShowsWheel(console.text) && !o.pushOnce) return;
    bool idle=o.xboxes.empty() && Now()-console.seenAt.load()/1000.0>=IdleSeconds;
    if(!s.reachable && idle && Now()<s.probedAt+IdleProbeSeconds) return;
    // Nor waiting while a save session has its FTP server: again a second
    // later, so this mark never makes a copy wait for a push that only waits.
    std::unique_lock<std::mutex> ftpHold(FtpLockFor(console.address),std::try_to_lock);
    if(!ftpHold.owns_lock()) return;
    s.probedAt=Now();
    Busy busy(&console);
    FtpClient ftp(console.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) {
        // Only to look again: quietly, as Aurora may still be starting.
        // The timed look waits its whole interval, so a console that's off
        // isn't tried every few seconds; one that just started is tried again soon.
        if(recheck && !scanDue) {
            if(!console.recheck) s.installedAt=Now();
            s.nextProbe=Now()+ProbeDownSeconds;
            return;
        }
        if(s.reachable || !s.toldDown) {
            XboxLog(console,"waiting for its FTP server (Aurora): %s",ftp.Error());
            XboxEvent(console,EventInfo,"Waiting for Aurora");
        }
        if(s.reachable || !s.downSince) s.downSince=Now();
        s.reachable=false; s.toldDown=true; s.toldWaiting=false; s.nextProbe=Now()+ProbeDownSeconds;
        console.ftp=1;
        s.finished=o.pushOnce;
        return;
    }
    bool back=!s.reachable;
    s.reachable=true; s.toldDown=false;
    console.ftp=2;
    if(back) {
        XboxLog(console,"its FTP server answers.");
        XboxEvent(console,EventXbox,"Aurora answers",std::string("Aurora on ")+console.text+" answers");
        // Back in Aurora: a guest still without a profile gets one now.
        if(!o.pushOnce && !GuestsWithoutProfile().empty()) MakeProfilesSoon(10);
        // Aurora started: its name on its screen, so it's told from the others.
        if(o.showName && !o.pushOnce) {
            Console* c=&console;
            std::thread([c,o]() {
                std::string error;
                if(!ShowName(*c,o,error)) XboxLog(*c,"couldn't show its name on its screen: %s.",error.c_str());
            }).detach();
        }
        s.upSince=Now();
        online=o.pushOnce || !s.downSince || console.seenAt.load()/1000.0>=s.downSince || o.onlineWait<=0;
    }
    bool lookUpdates=false;
    if(recheck) {
        lookUpdates=console.recheck;
        console.recheck=false;
        s.installedAt=Now();
        std::string before=s.installedSeen;
        std::vector<InstalledGame> found, godPackages;
        LookInstalled(console,s,ftp,o,found,godPackages);
        std::string key=std::string("installed:")+console.text;
        tasks::Every(key,"Look at what's installed on it",o.installedEvery,TaskWhere(console.address));
        tasks::Ran(key,true);
        if(s.installedSeen!=before) {
            XboxLog(console,"what's installed on it changed; its game folders are written again.");
            s.installedChanged=true;
            pushDue=settled;
        }
    }
    if(o.filter && (back || pushDue)) GuardFilter(console,ftp,back,o);
    if(o.auroraScripts && DefaultLayout(o) && (back || pushDue || scanDue)) FinishMove(console,s,ftp,o);
    if(back || pushDue) GuardAppArt(console,ftp,o);
    if(pushDue && !online && !s.toldWaiting) {
        XboxLog(console,"waiting for it to come online before writing game folders (its NetISO plugin connects to this server; at most %.0f s).",o.onlineWait);
        s.toldWaiting=true;
    }
    if(pushDue && online) {
        SyncResult result;
        tasks::Run task("push","Write its game folders (tiles)",TaskWhere(console.address));
        s.attempted=true; s.toldWaiting=false;
        double holdFrom=std::max(startedAt,FoldersChangedAt.load()/1000.0);
        bool missing=FoldersMissing;
        // Before the push's own connections to this server count as the console's.
        if(o.followAddress) FollowAddress(console,s,ftp,o);
        // Tiles from before the NetDisc360 folders move first, so the push finds them.
        if(DefaultLayout(o) && !s.moveChecked) {
            int moved=MoveOldFolder(console,ftp,o);
            s.moveChecked=moved>=0;
            if(moved>0) s.moveRestart=true;
        }
        std::vector<InstalledGame> installed, godPackages;
        LookInstalled(console,s,ftp,o,installed,godPackages);
        s.installedAt=Now();
        s.artFound=0;  // This push writes what was found so far.
        bool pushed=Push(console,ftp,result,(o.pushOnce || Now()-holdFrom>=o.removeWait) && !missing,o,installed,godPackages,s.artWants);
        if(!pushed) task.Fail("Writing them stopped (its FTP server); the log says why. It tries again in 30 s.");
        else if(result.failed) task.Fail(std::to_string(result.failed)+(result.failed==1 ? " folder" : " folders")+" couldn't be written; the log says which. It tries again soon.");
        else {
            char said[160]; _snprintf_s(said,sizeof(said),_TRUNCATE,"%d added, %d updated, %d removed, %d kept",result.added,result.updated,result.removed,result.kept);
            task.Step(said);
        }
        if(pushed) {
            s.everPushed=true; s.pushed=state; s.installedChanged=false;
            console.recheck=false;  // The push looked at everything a recheck would.
            lookUpdates=true;
            console.synced=(long long)time(NULL);
            RefreshWake(console,ftp,o);
            if(o.filter) { RefreshInstallFilter(console,ftp,o); RefreshRecentFilter(console,ftp,o); }
            PutPartyApp(console,ftp,o);
            if(o.auroraScripts) RefreshAuroraScripts(console,s,ftp,o);
            // Aurora's list still has the moved games at their old place: its
            // scripts move them as it starts.
            if(s.moveRestart) {
                s.moveRestart=false;
                if(!o.auroraScripts)
                    XboxLog(console,"Aurora's scripts are off in NetDisc360's settings, so its list can't follow the moved games: it adds them again as new games after its next scan of %s.",o.xboxFolder.c_str());
                else if(!(o.restartAurora && RestartAurora(console,o,"so its list follows the games to their new folder")))
                    XboxEvent(console,EventInfo,"Restart Aurora so its list follows the games to their new folder",
                              "Restart Aurora on "+std::string(console.text)+" so its list follows the games to their new folder");
                // A scan once it's back, which also looks for what its scripts did (FinishMove).
                if(o.scan && !s.scanTries) { s.scanTries=o.pushOnce ? 1 : ScanTries; s.scanAt=Now()+(o.pushOnce ? 0 : ScanRetrySeconds); }
            }
            // Folders held while a game folder is missing wait for it to come
            // back, which changes the state (see WatchLoop).
            s.retryAt=result.failed ? Now()+RetryFailedSeconds : result.held && !missing ? holdFrom+o.removeWait : result.skipped ? Now()+RetrySkippedSeconds : 0;
            if(result.added || result.removed) {
                if(o.scan) { s.scanTries=o.pushOnce ? 1 : ScanTries; s.scanAt=Now(); scanDue=true; }
                else XboxLog(console,"Aurora shows the changes after its next scan of %s.",o.xboxFolder.c_str());
            }
        } else s.nextProbe=Now()+30;
    }
    if(lookUpdates) LookTitleUpdates(console,ftp,o);
    if(scanDue) {
        tasks::Run task("scan","Start Aurora's scan of the game folders",TaskWhere(console.address));
        bool started=StartScan(console,ftp,o);
        if(!started) task.Fail("Aurora didn't start it; the log says why");
        if(started) s.scanTries=0;
        else if(--s.scanTries) s.scanAt=Now()+ScanRetrySeconds;
        else XboxLog(console,"Aurora shows the changes after its next scan of %s.",o.xboxFolder.c_str());
    }
    // --push-once: done, unless the icon sites are to be asked first (see ConsoleLoop).
    if(o.pushOnce && s.attempted && !s.scanTries && s.artWants.empty()) s.finished=true;
    ftp.Close();
    if(s.restartWanted) RestartWhenSafe(console,s,o,1);  // This session is done.
}

// The games' fingerprint, and whether it has settled, for the consoles' threads.
std::mutex GamesLock;
std::string GamesState;
bool GamesSettled;

// The icons and names of Games on Demand packages that its push wanted from
// the sites (see GodArtFor's online), asked for once the push is done, so the
// sites' waits never hold the console's FTP: the dashboard can start a game
// meanwhile. A title at a time, so a push that comes due meanwhile (a new
// game) waits for one title's answers at most. Once all were asked, if any
// was found (here, or by another console's look-up since its push), the next
// push comes at once and writes it.
void LookUpWantedArt(Console& console, PushState& s) {
    Options o=Current();
    ArtWants::iterator first=s.artWants.begin();
    DWORD titleId=first->first;
    WantedArt wanted=first->second;
    s.artWants.erase(first);
    GodArt art=GodArtFor(o,titleId,wanted.listed,wanted.name,true);
    if((wanted.icon && !art.icon.empty()) || (wanted.name && art.named)) ++s.artFound;
    if(!s.artWants.empty()) return;
    if(s.artFound) {
        XboxLog(console,"its Xbox home gets the icon or name of %s, found just now; writing %s.",Count(s.artFound,"game","games").c_str(),s.artFound==1 ? "it" : "them");
        s.artFound=0;
        s.retryAt=Now();
    } else if(o.pushOnce && s.attempted && !s.scanTries) s.finished=true;
}

// One console's push thread, so a console that is off (its FTP connection
// waits up to 15 s) doesn't hold up the others.
void ConsoleLoop(Console* console, PushState* s, double startedAt) {
    while(!s->finished) {
        std::string state;
        bool settled;
        { std::lock_guard<std::mutex> hold(GamesLock); state=GamesState; settled=GamesSettled; }
        bool asked=false;
        if(console->push && Current().push) {
            PushTo(*console,*s,state,settled,startedAt);
            // One wanted title a turn, PushTo's turn between them.
            if(!s->artWants.empty() && !s->finished) { LookUpWantedArt(*console,*s); asked=true; }
        }
        if(!s->finished && !asked) Sleep(1000);
    }
}

bool Save();
void NoteOwnAddresses();

// Notes games that came or went, for the dashboard's activity.
void NoteChanges(const std::set<std::string>& before, const std::set<std::string>& now) {
    std::vector<std::string> added,removed;
    for(std::set<std::string>::const_iterator i=now.begin();i!=now.end();++i) if(!before.count(*i)) added.push_back(*i);
    for(std::set<std::string>::const_iterator i=before.begin();i!=before.end();++i) if(!now.count(*i)) removed.push_back(*i);
    if(added.size()==1) Event(EventGood,"New game: %s",WithoutIso(added[0]).c_str());
    else if(!added.empty()) Event(EventGood,"%d new games in your folders",int(added.size()));
    if(removed.size()==1) Event(EventInfo,"Game gone from your folders: %s",WithoutIso(removed[0]).c_str());
    else if(!removed.empty()) Event(EventInfo,"%d games gone from your folders",int(removed.size()));
}

// Keeps the consoles that connected in the settings file, now and then.
void RememberConsoles() {
    static std::map<DWORD,long long> saved;
    std::vector<Console*> consoles=AllConsoles();
    bool save=false;
    for(size_t i=0;i<consoles.size();++i) {
        long long at=consoles[i]->seenAt;
        if(at<0) continue;
        long long seen=(long long)time(NULL)-(long long)(Now()-at/1000.0);
        bool known=false, changed=false;
        {
            std::lock_guard<std::mutex> consoleLock(ConsoleLock);
            const Console& c=*consoles[i];
            if(c.hiddenAt!=-2 && at<=c.hiddenAt) continue;  // Forgotten on the dashboard.
            std::lock_guard<std::mutex> hold(SettingsLock);
            for(size_t k=0;k<Known.size() && !known;++k) {
                if(Known[k].address!=c.text) continue;
                Known[k].seen=seen; known=true;
                if(!c.name.empty() && Known[k].name!=c.name) { Known[k].name=c.name; changed=true; }
                if(Known[k].identity!=c.identity) { Known[k].identity=c.identity; changed=true; }
            }
            if(!known) Known.push_back({c.text,seen,c.name,c.identity});
        }
        std::map<DWORD,long long>::iterator last=saved.find(consoles[i]->address);
        if(!known || changed || last==saved.end() || seen-last->second>600) { saved[consoles[i]->address]=seen; save=true; }
    }
    if(save) Save();
}

// Watches the game folders and keeps each console's game folders in step with
// them, each console on its own thread. A console is only contacted when there is
// something to do: the games changed (and have settled), or a scan or a
// skipped game is still due. Until its FTP server (Aurora) answers, it's tried
// every ProbeDownSeconds.
//
// A game folder that Aurora finds while the Xbox is still coming online gets
// no online lookup, so no name or art, ever: Banjo 38 s after a boot, and 17
// of 26 folders written as soon as Aurora's FTP answered after a reboot (seen
// on the console, 2026-10-17). Aurora's FTP answers well before the Xbox can
// reach out (its NetISO plugin lists "No Server!" for a minute or two). So
// after its FTP server comes back, the folders are written once the Xbox has
// connected to this server, which only a working network can, or after
// onlineWait seconds at most. A game run over NetISO while Aurora was away
// keeps sending requests, so there's no wait after it.
//
// Game folders whose game is gone are only removed removeWait seconds after
// the start, or after the game folders were last changed on the dashboard: a
// games drive can come up after a server started with Windows, and folders
// get added one at a time. Removing them early would drop the games from
// Aurora, with their art and stats. With no game folders set at all (a new install), nothing is written.
void WatchLoop() {
    std::string previous;
    const double startedAt=Now();
    double changedAt=-1e9;
    std::map<DWORD,PushState> states;
    std::set<std::string> names;
    std::string state;
    double nextScan=0;
    for(int tick=0;;++tick) {
        bool soon=ScanSoon.exchange(false);
        if(!tick || soon || Now()>=nextScan) {
            double began=Now();
            std::vector<IsoFile> isos=Isos();
            nextScan=Now()+std::max(1.0,std::min(ScanMostSeconds,(Now()-began)*ScanEffort))-0.05;
            if(!tick) tasks::Every("library","Look through the game folders",0);
            {
                std::string missing;
                if(FoldersMissing) { std::lock_guard<std::mutex> hold(MissingLock); missing="Not there: "+MissingFolders; }
                tasks::Ran("library",missing.empty(),missing,(long long)time(NULL)+(long long)(nextScan-Now()+0.99));
            }
            state=Fingerprint(isos);
            if(state!=previous || !tick) {
                if(state!=previous && (!previous.empty() || changedAt>-1e9)) changedAt=Now();
                previous=state;
                std::set<std::string> now;
                for(size_t i=0;i<isos.size();++i) now.insert(isos[i].name);
                if(tick) NoteChanges(names,now);
                names.swap(now);
                NoteFirstSeen(isos);
                std::lock_guard<std::mutex> hold(GamesListLock);
                GamesList=isos; ++GamesVersion; GamesScanned=true;
            }
        }
        Options o=Current();
        // A missing game folder coming back pushes again, removing what is really gone.
        char generation[16]; _snprintf_s(generation,sizeof(generation),_TRUNCATE,"#%d%s",PushGeneration.load(),FoldersMissing ? "!" : "");
        { std::lock_guard<std::mutex> hold(GamesLock); GamesState=state+generation; GamesSettled=Now()-changedAt>=SettleSeconds && !o.folders.empty(); }
        if(tick%10==0) RememberConsoles();
        if(tick%60==0) NoteOwnAddresses();
        if(o.push) {
            std::vector<Console*> consoles=AllConsoles();
            bool finished=true,failed=false;
            for(size_t i=0;i<consoles.size();++i) {
                if(!consoles[i]->push) continue;
                bool added=!states.count(consoles[i]->address);
                PushState& s=states[consoles[i]->address];  // Never erased, so the thread's pointer stays valid.
                if(added) std::thread(ConsoleLoop,consoles[i],&s,startedAt).detach();
                finished=finished && s.finished;
                failed=failed || !s.everPushed;
            }
            // --push-once (the tests): ends when every console given is done,
            // as a server that quits (its marker for Aurora's filter goes).
            // _Exit, as exit's destructors would pull the settings and lists
            // from under the threads that still run (AuroraLoop crashed in
            // Current() on CI).
            if(o.pushOnce && !states.empty() && finished) { ServerStopping(); fflush(NULL); _Exit(failed ? 1 : 0); }
        }
        Sleep(1000);
    }
}

// Counts the bytes of each extracted game for the dashboard, which takes
// reading every file's entry, so it's done here rather than in WatchLoop.
void SizeLoop() {
    for(;;) {
        std::vector<IsoFile> games;
        { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList; }
        {   // And the copies not served, for the dashboard's conflicts.
            std::lock_guard<std::mutex> hold(DuplicatesLock);
            for(size_t i=0;i<Conflicts.size();++i) games.insert(games.end(),Conflicts[i].copies.begin()+1,Conflicts[i].copies.end());
        }
        for(size_t i=0;i<games.size();++i) {
            if(games[i].kind!=DiscFolder) continue;
            {
                std::lock_guard<std::mutex> hold(GamesListLock);
                std::map<std::string,std::pair<long long,U64> >::const_iterator known=FolderSizes.find(games[i].path);
                if(known!=FolderSizes.end() && known->second.first==games[i].modified) continue;
            }
            U64 bytes=FolderBytes(games[i].path);
            std::lock_guard<std::mutex> hold(GamesListLock);
            FolderSizes[games[i].path]=std::make_pair(games[i].modified,bytes);
            ++GamesVersion;
        }
        Sleep(3000);
    }
}

// The settings file ------------------------------------------------------------

std::mutex SaveLock;

std::string AddressList(const std::vector<DWORD>& xboxes) {
    std::string list;
    for(size_t i=0;i<xboxes.size();++i) {
        char text[16]; AddressText(xboxes[i],text,sizeof(text));
        list+=(i ? ", " : "")+std::string(text);
    }
    return list;
}

// Addresses separated by commas, semicolons or spaces; false at one that isn't.
bool ReadAddresses(const std::string& list, std::vector<DWORD>& out, std::string& bad) {
    std::string text=list;
    for(size_t i=0;i<text.size();++i) if(text[i]==',' || text[i]==';' || text[i]=='\t') text[i]=' ';
    for(size_t at=0;(at=text.find_first_not_of(' ',at))!=std::string::npos;) {
        size_t end=text.find(' ',at);
        std::string one=text.substr(at,end==std::string::npos ? std::string::npos : end-at);
        at=end;
        DWORD address=inet_addr(one.c_str());
        if(address==INADDR_NONE || !address) { bad=one; return false; }
        if(std::find(out.begin(),out.end(),address)==out.end()) out.push_back(address);
    }
    return true;
}

std::string Number(long long n) { char text[24]; _snprintf_s(text,sizeof(text),_TRUNCATE,"%lld",n); return text; }

// An address the page or the settings file names a console by, if it's
// written as the dashboard writes them (10.10.1.42); "" if not. inet_addr
// also takes 10.10.298, 012.012.01.052 and anything after a space, so one
// console could be listed under any number of names, and a line break
// would go into the log.
std::string CanonicalAddress(const std::string& typed) {
    DWORD at=inet_addr(typed.c_str());
    if(typed.empty() || at==INADDR_NONE || !at) return std::string();
    char text[16]; AddressText(at,text,sizeof(text));
    return typed==text ? typed : std::string();
}

// Writes the settings to the settings file, if there is one. Keys this
// version doesn't use (the window's theme, say) stay as they were.
// A count the settings file gives, such as how many folders it lists: one
// from a file made by hand or a backup could otherwise be any number.
long long Listed(const config::File& f, const char* key) { return std::max(0LL,std::min(1000LL,f.Number(key,0))); }

// A version as the settings file and the dashboard take it: what a tag can hold.
std::string CleanVersion(const std::string& version) {
    std::string out;
    for(size_t i=0;i<version.size() && out.size()<40;++i) {
        char c=version[i];
        if((c>='0' && c<='9') || (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='.' || c=='-' || c=='+') out+=c;
    }
    return out;
}

// The update history as one setting: "version|time|how|from|backup", comma between.
std::string HistoryText(const std::vector<Installed>& history) {
    std::string text;
    for(size_t i=0;i<history.size();++i)
        text+=(i ? "," : "")+history[i].version+"|"+Number(history[i].at)+"|"+history[i].how+"|"+history[i].from+"|"+history[i].backup;
    return text;
}

std::vector<Installed> ReadHistory(const std::string& text) {
    std::vector<Installed> out;
    for(size_t at=0;at<text.size();) {
        size_t end=text.find(',',at);
        if(end==std::string::npos) end=text.size();
        std::vector<std::string> parts;
        for(size_t p=at;p<=end;) {
            size_t bar=text.find('|',p);
            if(bar==std::string::npos || bar>end) bar=end;
            parts.push_back(text.substr(p,bar-p));
            p=bar+1;
        }
        at=end+1;
        if(parts.size()<3) continue;
        Installed e;
        e.version=CleanVersion(parts[0]);
        e.at=atoll(parts[1].c_str());
        e.how=parts[2]=="app" || parts[2]=="other" || parts[2]=="failed" ? parts[2] : "first";
        e.from=parts.size()>3 ? CleanVersion(parts[3]) : std::string();
        e.backup=parts.size()>4 && backup::Named(parts[4]) ? parts[4] : std::string();
        if(!e.version.empty()) out.push_back(e);
    }
    if(out.size()>HistoryKeep) out.erase(out.begin(),out.end()-HistoryKeep);
    return out;
}

// Adds this start to the update history: an update NetDisc360 installed (or
// one that didn't start, so this version was put back), or a version that
// came another way; false if there's nothing to add. Under SettingsLock.
bool NoteStart(const std::string& updatedFrom, const std::string& updateTo, const std::string& backupName) {
    long long now=(long long)time(NULL);
    std::string last;
    for(size_t i=UpdateHistory.size();i-->0 && last.empty();) if(UpdateHistory[i].how!="failed") last=UpdateHistory[i].version;
    Installed e;
    e.at=now;
    if(!updatedFrom.empty() && updatedFrom!=NETDISC_VERSION) {
        e.version=NETDISC_VERSION; e.from=CleanVersion(updatedFrom); e.how="app"; e.backup=backupName;
    } else if(!updateTo.empty()) {
        e.version=CleanVersion(updateTo); e.from=NETDISC_VERSION; e.how="failed"; e.backup=backupName;
        UpdateHistory.push_back(e);
        if(last==NETDISC_VERSION) e.version.clear();
        else { e.version=NETDISC_VERSION; e.from=last; e.how=last.empty() ? "first" : "other"; e.backup.clear(); }
    } else if(last!=NETDISC_VERSION) {
        e.version=NETDISC_VERSION; e.from=last; e.how=last.empty() ? "first" : "other";
    } else return false;
    if(!e.version.empty()) UpdateHistory.push_back(e);
    if(UpdateHistory.size()>HistoryKeep) UpdateHistory.erase(UpdateHistory.begin(),UpdateHistory.end()-HistoryKeep);
    return true;
}

bool Save() {
    PartyNews();
    // What's saved is read once it's this call's turn, so the last to write
    // the file writes the newest settings, consoles and party.
    std::lock_guard<std::mutex> saving(SaveLock);
    Options o;
    std::vector<KnownConsole> known;
    { std::lock_guard<std::mutex> hold(SettingsLock); o=Settings; known=Known; }
    if(o.configPath.empty()) return false;
    Party party=CurrentParty();
    config::File f;
    f.Load(o.configPath);
    long long before=Listed(f,"folders");
    f.Set("folders",Number((long long)o.folders.size()));
    for(size_t i=0;i<o.folders.size();++i) f.Set(("folder"+Number((long long)i+1)).c_str(),config::ToUtf8(o.folders[i]));
    for(long long i=(long long)o.folders.size()+1;i<=before;++i) f.Remove(("folder"+Number(i)).c_str());
    f.Set("xbox",AddressList(o.xboxes));
    f.Set("ftp_user",o.ftpUser);
    f.Set("ftp_password",config::Protect(o.ftpPassword));
    f.Set("xbox_folder",o.xboxFolder);
    f.Set("xbox_layout","2");
    f.Set("aurora",o.aurora);
    if(CanPush) f.Set("push",o.push ? "1" : "0");
    f.Set("category",o.filter ? "1" : "0");
    f.Set("scan",o.scan ? "1" : "0");
    f.Set("setup_done",o.setupDone ? "1" : "0");
    f.Set("wizard_done",o.wizardDone ? "1" : "0");
    f.Set("told_tray",o.toldTray ? "1" : "0");
    f.Set("web_lan",o.webLan ? "1" : "0");
    if(!PasswordFixed) f.Set("web_password",web::PasswordHash());
    f.Set("backup_every",Number(o.backupEvery));
    f.Set("backup_keep",Number(o.backupKeep));
    f.Set("update_check",o.updateCheck ? "1" : "0");
    f.Set("update_auto",o.updateAuto ? "1" : "0");
    f.Set("update_prerelease",o.updatePrerelease ? "1" : "0");
    f.Set("wake",o.wake ? "1" : "0");
    f.Set("wake_mac",o.wakeMac);
    f.Set("save_backup",o.saveBackup ? "1" : "0");
    f.Set("save_keep",Number(o.saveKeep));
    f.Set("tu_auto",o.tuAuto ? "1" : "0");
    f.Set("tu_folder",o.tuFolder);
    f.Set("tu_auto_hour",Number(o.tuAutoHour));
    f.Set("tu_ahead",o.tuAhead ? "1" : "0");
    f.Set("tu_push",o.tuPush ? "1" : "0");
    f.Set("save_follow",o.saveFollow ? "1" : "0");
    f.Set("sync_url",o.syncUrl);
    f.Set("sync_key",o.syncKey.empty() ? std::string() : config::Protect(o.syncKey));
    f.Set("sync_id",o.syncId);
    f.Set("sync_name",o.syncName);
    f.Set("stats_share",o.statsShare);
    f.Set("stats_id",o.statsShare=="yes" ? o.statsId : std::string());
    f.Set("skip_installed",o.skipInstalled ? "1" : "0");
    f.Set("installed_folders",o.installedFolders);
    f.Set("aurora_scripts",o.auroraScripts ? "1" : "0");
    f.Set("tidy_aurora",o.tidyAurora ? "1" : "0");
    f.Set("plugin_set",o.pluginSet);
    f.Set("plugin_kit",o.pluginKit);
    f.Set("restart_aurora",o.restartAurora ? "1" : "0");
    f.Set("aurora_web_user",o.auroraWebUser);
    f.Set("aurora_web_password",config::Protect(o.auroraWebPassword));
    f.Set("aurora_web_port",Number(o.auroraWebPort));
    f.Set("follow_address",o.followAddress ? "1" : "0");
    f.Set("keep_awake",o.keepAwake ? "1" : "0");
    f.Set("show_name",o.showName ? "1" : "0");
    f.Set("auto_off_minutes",std::to_string(o.autoOffMinutes));
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        std::string own;
        for(size_t i=0;i<OwnAddresses.size();++i) own+=(i ? "," : "")+OwnAddresses[i];
        f.Set("own_addresses",own);
        if(UpdatedFrom.empty()) f.Remove("updated_from");
        else f.Set("updated_from",UpdatedFrom);
        if(UpdateTo.empty()) f.Remove("update_to");
        else f.Set("update_to",UpdateTo);
        if(UpdateSkip.empty()) f.Remove("update_skip");
        else f.Set("update_skip",UpdateSkip);
        if(UpdateBackup.empty()) f.Remove("update_backup");
        else f.Set("update_backup",UpdateBackup);
        f.Set("update_history",HistoryText(UpdateHistory));
    }
    std::map<std::string,Choice> choices;
    { std::lock_guard<std::mutex> hold(DuplicatesLock); choices=Choices; }
    before=Listed(f,"choices");
    f.Set("choices",Number((long long)choices.size()));
    long long n=0;
    for(std::map<std::string,Choice>::const_iterator c=choices.begin();c!=choices.end();++c) {
        std::string copies;
        for(std::set<std::string>::const_iterator k=c->second.copies.begin();k!=c->second.copies.end();++k) copies+=(copies.empty() ? "" : ",")+*k;
        f.Set(("choice"+Number(++n)).c_str(),c->first+"|"+copies+"|"+config::ToUtf8(c->second.path));
    }
    for(long long i=n+1;i<=before;++i) f.Remove(("choice"+Number(i)).c_str());
    f.Set("tile_mode",o.tileMode);
    std::map<std::string,TileChoice> tileChoices;
    { std::lock_guard<std::mutex> hold(SettingsLock); tileChoices=TileChoices; }
    before=Listed(f,"tile_choices");
    n=0;
    for(std::map<std::string,TileChoice>::const_iterator c=tileChoices.begin();c!=tileChoices.end();++c) {
        if(c->second.mode.empty() && c->second.games.empty()) continue;
        std::string value=c->first+"|"+c->second.mode;
        for(std::map<std::string,std::string>::const_iterator g=c->second.games.begin();g!=c->second.games.end();++g) value+="|"+g->second+":"+config::ToUtf8(g->first);
        f.Set(("tile_choice"+Number(++n)).c_str(),value);
    }
    f.Set("tile_choices",Number(n));
    for(long long i=n+1;i<=before;++i) f.Remove(("tile_choice"+Number(i)).c_str());
    before=Listed(f,"consoles");
    f.Set("consoles",Number((long long)known.size()));
    // Preserve address|seen[|id|name] for older builds. Bind the extra
    // digests to the address too in case an older build reorders the list.
    for(size_t i=0;i<known.size();++i) {
        const KnownConsole& c=known[i];
        std::string n=Number((long long)i+1), key="console_identity"+n;
        f.Set(("console"+n).c_str(),c.address+"|"+Number(c.seen)+
              (c.name.empty() && c.identity.udn.empty() ? std::string() : "|"+c.identity.udn+"|"+c.name));
        if(c.identity.serial.empty() && c.identity.adapter.empty()) f.Remove(key.c_str());
        else f.Set(key.c_str(),c.address+"|"+c.identity.serial+"|"+c.identity.adapter);
    }
    for(long long i=(long long)known.size()+1;i<=before;++i) {
        f.Remove(("console"+Number(i)).c_str());
        f.Remove(("console_identity"+Number(i)).c_str());
    }
    SaveParty(f,party);
    SavePartyPresets(f,PartyPresetsNow());
    SaveGuestProfiles(f,GuestProfilesNow());
    SaveGuestStats(f,GuestStatsNow());
    SaveUsers(o.configPath,party);
    if(f.Save(o.configPath)) return true;
    static bool told;
    if(!told) Log("Couldn't save the settings in %s; changes last until the server stops.",config::FromUtf8(o.configPath).c_str());
    told=true;
    return false;
}

bool Flag(const config::File& f, const char* key, bool fallback) {
    std::string value=f.Get(key);
    return value.empty() ? fallback : value!="0";
}

std::vector<std::string> SplitCommandLine(const std::string& line) {
    std::vector<std::string> args;
    std::string arg;
    bool quoted=false,any=false;
    for(size_t i=0;i<line.size();++i) {
        char c=line[i];
        if(c=='"') { quoted=!quoted; any=true; }
        else if((c==' ' || c=='\t') && !quoted) { if(any) args.push_back(arg); arg.clear(); any=false; }
        else { arg+=c; any=true; }
    }
    if(any) args.push_back(arg);
    return args;
}

bool ParseArguments(const std::vector<std::string>& args, Options& o, bool fromFile=false);

// The settings file's values over the command line's. The window kept extra
// command-line options in "options"; they come first, so the other keys win.
// An install id for the statistics: 32 lower-case hex digits (stats::NewInstall).
bool GoodInstall(const std::string& id) {
    if(id.size()!=32) return false;
    for(size_t i=0;i<id.size();++i) if(!((id[i]>='0' && id[i]<='9') || (id[i]>='a' && id[i]<='f'))) return false;
    return true;
}

bool LoadConfig(Options& o) {
    config::File f;
    if(!f.Load(o.configPath)) return false;
    if(!f.Get("options").empty() && !ParseArguments(SplitCommandLine(config::FromUtf8(f.Get("options"))),o,true))
        Log("The settings file's options (%s) aren't all understood; see netdisc -h.",config::FromUtf8(f.Get("options")).c_str());
    if(f.Has("folders")) {
        o.folders.clear();
        for(long long i=1,n=Listed(f,"folders");i<=n;++i) {
            std::string folder=f.Get(("folder"+Number(i)).c_str());
            if(!folder.empty()) o.folders.push_back(CleanFolder(config::FromUtf8(folder)));
        }
    }
    if(f.Has("xbox")) {
        std::vector<DWORD> xboxes; std::string bad;
        if(ReadAddresses(f.Get("xbox"),xboxes,bad)) o.xboxes=xboxes;
        else Log("The settings file's consoles list has \"%s\", which isn't an IPv4 address; it's left out.",bad.c_str());
    }
    if(!f.Get("ftp_user").empty()) o.ftpUser=f.Get("ftp_user");
    std::string password;
    if(f.Has("ftp_password") && config::Unprotect(f.Get("ftp_password"),password)) o.ftpPassword=password;
    if(!f.Get("xbox_folder").empty()) o.xboxFolder=f.Get("xbox_folder");
    // Settings from before the NetDisc360 folders have the Xbox folder of
    // then, Hdd1:\NetISO, which was the default; it is the new default now,
    // and the consoles' tiles move there (MoveOldFolder). Saved again, the
    // settings say so (xbox_layout), so a later choice of the old folder stays.
    if(f.Get("xbox_layout").empty()) {
        std::string folder=o.xboxFolder;
        while(folder.size()>1 && folder[folder.size()-1]=='/') folder.erase(folder.size()-1);
        if(!_stricmp(folder.c_str(),OldXboxFolder)) o.xboxFolder=DefaultXboxFolder;
    }
    if(!f.Get("aurora").empty()) o.aurora=f.Get("aurora");
    o.push=Flag(f,"push",o.push);
    o.filter=Flag(f,"category",o.filter);
    o.scan=Flag(f,"scan",o.scan);
    o.setupDone=Flag(f,"setup_done",o.setupDone);
    // A settings file from before the wizard: that copy was set up already.
    o.wizardDone=Flag(f,"wizard_done",true);
    o.toldTray=Flag(f,"told_tray",o.toldTray);
    o.webLan=Flag(f,"web_lan",o.webLan);
    if(f.Has("web_port")) o.webPort=int(f.Number("web_port",o.webPort));
    if(!PasswordFixed) web::SetPasswordHash(f.Get("web_password"));
    if(f.Has("backup_every")) o.backupEvery=std::max(0,std::min(365,int(f.Number("backup_every",o.backupEvery))));
    if(f.Has("backup_keep")) o.backupKeep=std::max(1,std::min(100,int(f.Number("backup_keep",o.backupKeep))));
    o.updateCheck=Flag(f,"update_check",o.updateCheck);
    o.updateAuto=Flag(f,"update_auto",o.updateAuto);
    o.updatePrerelease=Flag(f,"update_prerelease",o.updatePrerelease);
    o.wake=Flag(f,"wake",o.wake);
    if(f.Has("wake_mac")) o.wakeMac=wake::CleanMac(f.Get("wake_mac"));
    o.saveBackup=Flag(f,"save_backup",o.saveBackup);
    o.saveFollow=Flag(f,"save_follow",o.saveFollow);
    if(f.Has("save_keep")) o.saveKeep=std::max(1,std::min(100,int(f.Number("save_keep",o.saveKeep))));
    if(f.Has("save_delay")) o.saveDelay=double(std::max(0,std::min(600,int(f.Number("save_delay",10)))));  // Only for the tests.
    if(f.Has("save_retry")) o.saveRetry=double(std::max(1,std::min(600,int(f.Number("save_retry",60)))));  // Only for the tests.
    o.tuAuto=Flag(f,"tu_auto",o.tuAuto);
    if(f.Has("tu_folder")) o.tuFolder=f.Get("tu_folder");
    if(f.Has("tu_auto_hour")) o.tuAutoHour=std::max(0,std::min(23,int(f.Number("tu_auto_hour",o.tuAutoHour))));
    o.tuAhead=Flag(f,"tu_ahead",o.tuAhead);
    o.tuPush=Flag(f,"tu_push",o.tuPush);
    if(f.Has("tu_auto_delay")) o.tuAutoDelay=double(std::max(0,std::min(86400,int(f.Number("tu_auto_delay",300)))));  // Only for the tests.
    if(f.Has("tu_auto_retry")) o.tuAutoRetry=double(std::max(1,std::min(86400,int(f.Number("tu_auto_retry",3600)))));  // Only for the tests.
    o.skipInstalled=Flag(f,"skip_installed",o.skipInstalled);
    if(f.Has("installed_folders")) o.installedFolders=f.Get("installed_folders");
    o.auroraScripts=Flag(f,"aurora_scripts",o.auroraScripts);
    o.tidyAurora=Flag(f,"tidy_aurora",o.tidyAurora);
    if(f.Has("plugin_set")) o.pluginSet=f.Get("plugin_set");
    o.pluginKit=f.Get("plugin_kit");
    o.restartAurora=Flag(f,"restart_aurora",o.restartAurora);
    if(!f.Get("aurora_web_user").empty()) o.auroraWebUser=f.Get("aurora_web_user");
    if(f.Has("aurora_web_password") && config::Unprotect(f.Get("aurora_web_password"),password)) o.auroraWebPassword=password;
    // The sync's key only where it was made (it's protected for this Windows
    // user): settings restored from another computer don't sync as that one.
    o.syncUrl=f.Get("sync_url"); o.syncName=f.Get("sync_name"); o.syncKey.clear(); o.syncId.clear();
    if(!f.Get("sync_key").empty() && config::Unprotect(f.Get("sync_key"),password) && !o.syncUrl.empty()) { o.syncKey=password; o.syncId=f.Get("sync_id"); }
    if(f.Get("stats_share")=="yes" || f.Get("stats_share")=="no") o.statsShare=f.Get("stats_share");
    o.statsId=o.statsShare=="yes" && GoodInstall(f.Get("stats_id")) ? f.Get("stats_id") : std::string();
    if(f.Has("aurora_web_port")) o.auroraWebPort=std::max(1,std::min(65535,int(f.Number("aurora_web_port",o.auroraWebPort))));
    o.followAddress=Flag(f,"follow_address",o.followAddress);
    o.keepAwake=Flag(f,"keep_awake",o.keepAwake);
    o.showName=Flag(f,"show_name",o.showName);
    if(f.Has("auto_off_minutes")) o.autoOffMinutes=std::max(0,std::min(1440,int(f.Number("auto_off_minutes",0))));
    if(IsTileMode(f.Get("tile_mode"))) o.tileMode=f.Get("tile_mode");
    {
        // "address|mode|style:listed name|..." (see TileChoice).
        std::map<std::string,TileChoice> tileChoices;
        for(long long i=1,n=Listed(f,"tile_choices");i<=n;++i) {
            std::string value=f.Get(("tile_choice"+Number(i)).c_str());
            std::vector<std::string> parts;
            for(size_t at=0;at<=value.size();) {
                size_t bar=value.find('|',at);
                if(bar==std::string::npos) bar=value.size();
                parts.push_back(value.substr(at,bar-at));
                at=bar+1;
            }
            if(parts.size()<2 || inet_addr(parts[0].c_str())==INADDR_NONE) continue;
            TileChoice& c=tileChoices[parts[0]];
            if(IsTileMode(parts[1])) c.mode=parts[1];
            for(size_t k=2;k<parts.size();++k) {
                size_t colon=parts[k].find(':');
                if(colon!=std::string::npos && colon+1<parts[k].size() && IsTileMode(parts[k].substr(0,colon)))
                    c.games[Lower(config::FromUtf8(parts[k].substr(colon+1)))]=parts[k].substr(0,colon);
            }
        }
        std::lock_guard<std::mutex> hold(SettingsLock);
        TileChoices.swap(tileChoices);
    }
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        OwnAddresses.clear();
        std::string own=f.Get("own_addresses");
        for(size_t at=0;at<own.size();) {
            size_t comma=own.find(',',at);
            if(comma==std::string::npos) comma=own.size();
            std::string one=own.substr(at,comma-at);
            if(inet_addr(one.c_str())!=INADDR_NONE && OwnAddresses.size()<OwnAddressesKept) OwnAddresses.push_back(one);
            at=comma+1;
        }
        UpdatedFrom=f.Get("updated_from");
        UpdateTo=f.Get("update_to");
        UpdateSkip=f.Get("update_skip");
        UpdateBackup=f.Get("update_backup");
        UpdateHistory=ReadHistory(f.Get("update_history"));
    }
    // Which copy of a game to play: "key|copy ids|path" (see Choice).
    {
        std::map<std::string,Choice> choices;
        for(long long i=1,n=Listed(f,"choices");i<=n;++i) {
            std::string value=f.Get(("choice"+Number(i)).c_str());
            size_t bar=value.find('|'), second=bar==std::string::npos ? bar : value.find('|',bar+1);
            if(second==std::string::npos || !bar || second+1>=value.size()) continue;
            Choice choice;
            choice.path=config::FromUtf8(value.substr(second+1));
            std::string copies=value.substr(bar+1,second-bar-1);
            for(size_t at=0;at<copies.size();) {
                size_t comma=copies.find(',',at);
                if(comma==std::string::npos) comma=copies.size();
                if(comma>at) choice.copies.insert(copies.substr(at,comma-at));
                at=comma+1;
            }
            choices[value.substr(0,bar)]=choice;
        }
        std::lock_guard<std::mutex> hold(DuplicatesLock);
        Choices.swap(choices);
    }
    std::vector<KnownConsole> known;
    for(long long i=1,n=Listed(f,"consoles");i<=n;++i) {
        std::string value=f.Get(("console"+Number(i)).c_str());
        size_t bar=value.find('|');
        if(bar==std::string::npos || !bar) continue;
        KnownConsole c = {value.substr(0,bar), atoll(value.c_str()+bar+1), std::string(), consoleid::Identity()};
        size_t idAt=value.find('|',bar+1), nameAt=idAt==std::string::npos ? idAt : value.find('|',idAt+1);
        if(nameAt!=std::string::npos) {
            c.identity.Media(Lower(value.substr(idAt+1,nameAt-idAt-1)),"");
            c.name=value.substr(nameAt+1);
        }
        std::string extra=f.Get(("console_identity"+Number(i)).c_str());
        size_t split=extra.find('|',bar+1);
        if(split!=std::string::npos && extra.substr(0,bar+1)==c.address+"|") {
            std::string serial=extra.substr(bar+1,split-bar-1), adapter=extra.substr(split+1);
            if(consoleid::Digest(serial,64)) c.identity.serial=serial;
            if(consoleid::Digest(adapter,16)) c.identity.adapter=adapter;
        }
        known.push_back(c);
    }
    // The LAN party: its consoles are addresses (a file made by hand could have anything).
    Party party;
    LoadParty(f,party);
    std::vector<PartyPreset> presets;
    LoadPartyPresets(f,presets);
    std::vector<GuestProfile> guestProfiles;
    LoadGuestProfiles(f,guestProfiles);
    { std::lock_guard<std::mutex> hold(GuestLock); GuestProfiles.swap(guestProfiles); }
    std::vector<GuestStats> stats;
    LoadGuestStats(f,stats);
    { std::lock_guard<std::mutex> hold(StatsLock); GuestStatsList.swap(stats); }
    LoadUsers(o.configPath);
    party.gamemaster=CanonicalAddress(party.gamemaster);
    for(size_t i=party.consoles.size();i-->0;)
        if(CanonicalAddress(party.consoles[i]).empty()) party.consoles.erase(party.consoles.begin()+long(i));
    TidyParty(party);
    {
        std::lock_guard<std::mutex> change(PartyChangeLock);
        std::lock_guard<std::mutex> hold(PartyLock);
        TheParty=party;
        PartyPresets.swap(presets);
    }
    std::lock_guard<std::mutex> hold(SettingsLock);
    Known.swap(known);
    return true;
}

// Wake-on-LAN and game saves ----------------------------------------------------

bool Text(const web::Value& v, const char* key, std::string& out);

// This computer's adapter toward the consoles, for the dashboard: its MAC
// address and IPv4 address (looked up once a minute).
void WakeAdapter(const Options& o, std::string& mac, std::string& address) {
    static std::mutex lock;
    static double at=-1000;
    static std::string lastMac, lastAddress;
    std::lock_guard<std::mutex> hold(lock);
    if(Now()-at>=60) {
        at=Now();
        DWORD toward=o.xboxes.empty() ? 0 : o.xboxes[0];
        if(!toward) { std::vector<Console*> consoles=AllConsoles(); if(!consoles.empty()) toward=consoles.back()->address; }
        if(!toward) toward=inet_addr("192.168.1.1");
        DWORD own=0, all=0;
        lastMac.clear(); lastAddress.clear();
        if(wake::Adapter(toward,lastMac,own,all)) { char text[16]; AddressText(own,text,sizeof(text)); lastAddress=text; }
    }
    mac=lastMac; address=lastAddress;
}

// What each console's wake.ini says, as last written or found (under WakeLock).
std::mutex WakeLock;
std::map<DWORD,std::string> WakeWritten;

// Keeps wake.ini in the helper's folder on a console (Hdd1:\Apps\NetDisc360)
// naming the adapter this computer reaches it with, so its launcher can
// wake this computer (see wake.h); takes it away when waking is off.
void RefreshWake(const Console& console, FtpClient& ftp, const Options& o) {
    std::string text;
    if(o.wake) {
        std::string mac; DWORD own=0, all=0;
        bool found=wake::Adapter(console.address,mac,own,all);
        if(!o.wakeMac.empty()) {
            mac=o.wakeMac;
            if(!found && own) all=htonl(ntohl(own)|0xFF);
        }
        if(!mac.empty() && own) text=wake::Ini(mac,own,all);
    }
    std::string path=XboxAppFolder(o)+"/wake.ini";
    {
        std::lock_guard<std::mutex> hold(WakeLock);
        std::map<DWORD,std::string>::const_iterator known=WakeWritten.find(console.address);
        if(known!=WakeWritten.end() && known->second==text) return;
    }
    std::vector<unsigned char> there;
    bool has=ftp.Retrieve(path.c_str(),there,4096);
    if(has && std::string(there.begin(),there.end())==text) { std::lock_guard<std::mutex> hold(WakeLock); WakeWritten[console.address]=text; return; }
    if(text.empty()) {
        if(has && !ftp.Delete(path.c_str())) { XboxLog(console,"couldn't delete %s: %s",path.c_str(),ftp.Error()); return; }
        if(has) XboxLog(console,"deleted %s: the Xbox doesn't wake this computer.",path.c_str());
        else if(o.wake) XboxLog(console,"no network adapter with a MAC address reaches it, so its launcher can't wake this computer.");
    } else {
        EnsureFolders(ftp,XboxAppFolder(o));
        if(!ftp.Store(path.c_str(),text.data(),text.size())) { XboxLog(console,"couldn't write %s: %s",path.c_str(),ftp.Error()); return; }
        XboxLog(console,"wrote %s, so its launcher can wake this computer (%s).",path.c_str(),text.substr(4,17).c_str());
    }
    std::lock_guard<std::mutex> hold(WakeLock);
    WakeWritten[console.address]=text;
}

std::string SavesFolder(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"Saves"; }
std::string SavePath(const Options& o, const std::string& name) {
#ifdef _WIN32
    return SavesFolder(o)+"\\"+name;
#else
    return SavesFolder(o)+"/"+name;
#endif
}

// The game a Title ID is among the served games, or "".
std::string GameOf(DWORD titleId) {
    std::vector<IsoFile> games=LatestGames();
    for(size_t i=0;i<games.size();++i) if(games[i].titleId==titleId) return WithoutIso(games[i].name);
    return std::string();
}

// The gamertags of the profiles signed in on a console, by XUID, from
// Aurora's web server: the console won't hand their packages out over FTP
// while they're signed in. Empty if Aurora doesn't answer.
std::map<std::string,std::string> SignedInTags(const Console& console, const Options& o) {
    std::map<std::string,std::string> tags;
    AuroraWeb aurora(console.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
    std::string body;
    web::Value v;
    if(!aurora.Get("/profile","/getProfileInfo",body) || !web::Parse(body,v) || v.type!=web::Value::Array) return tags;
    for(size_t i=0;i<v.items.size();++i) {
        const web::Value* xuid=v.items[i].Get("xuid");
        const web::Value* tag=v.items[i].Get("gamertag");
        if(!xuid || !tag || xuid->type!=web::Value::String || tag->type!=web::Value::String || tag->text.empty()) continue;
        std::string id=xuid->text;
        if(id.size()>2 && id[0]=='0' && (id[1]=='x' || id[1]=='X')) id.erase(0,2);
        for(size_t c=0;c<id.size();++c) id[c]=char(toupper((unsigned char)id[c]));
        if(id.size()==16 && id!="0000000000000000") tags[id]=tag->text;
    }
    return tags;
}

// Where a save backup came from, in its save.ini: the console and this
// computer (its name in the sync, else its own).
std::string ComputerName();
std::string FromLines(const Console& console, const Options& o) {
    return std::string("console=")+console.text+"\r\ncomputer="+(o.syncName.empty() ? ComputerName() : o.syncName)+"\r\n";
}

// Whether list (XUIDs with commas between) names xuid.
bool Names(const std::string& list, const std::string& xuid) {
    for(size_t at=0;at<=list.size();) {
        size_t comma=list.find(',',at); if(comma==std::string::npos) comma=list.size();
        if(!_stricmp(list.substr(at,comma-at).c_str(),xuid.c_str())) return true;
        at=comma+1;
    }
    return false;
}

// The backups a choice still waiting on the dashboard needs, which are never
// deleted (see Conflicts2), and what a console's saves of a game looked like
// when last backed up or put there (see SaveListed).
std::set<std::string> ConflictBackups();
void SawListing(DWORD address, DWORD titleId, const std::string& listing, const std::string& newest);
// The profiles whose saves of a game on console the dashboard asks about
// (see Conflicts2), added to list (XUIDs, commas between); false if none.
bool AddAsked(const Console& console, DWORD titleId, std::string& list);
// Those questions offer backup name as the console's saves from now on.
void AskWith(const Console& console, DWORD titleId, const std::string& name, const Options& o);

// One game's saves from a console into the Saves folder; false if the console
// couldn't be read. Logs what happened.
//
// While the dashboard asks which of a profile's saves of this game to keep,
// the backup is held for that profile (held=<XUIDs>; held=1 in older ones:
// every profile in it): kept, but never taken for that profile's newest, so
// a game played on meanwhile undoes neither answer, and the question offers
// these, the console's latest, from then on. hold: more profiles to hold so.
// spare: backups to keep however many there are (as a choice waiting does).
bool SaveGame(const Console& console, FtpClient& ftp, DWORD titleId, const std::string& game, const Options& o, saves::Result& r, std::string& error,
              const std::string& extra=std::string(), const std::string& hold=std::string(),
              const std::set<std::string>& spare=std::set<std::string>()) {
    std::string held=hold;
    const bool asked=AddAsked(console,titleId,held);
    std::set<std::string> keep=ConflictBackups();
    keep.insert(spare.begin(),spare.end());
    const std::string lines=FromLines(console,o)+extra+(held.empty() ? std::string() : "held="+held+"\r\n");
    if(!saves::Take(ftp,SavesFolder(o),titleId,config::ToUtf8(game),o.saveKeep,r,error,SignedInTags(console,o),lines,keep)) {
        XboxLog(console,"couldn't back up the saves of %s: %s",game.c_str(),config::FromUtf8(error).c_str());
        return false;
    }
    // These saves are in a backup now (r.name), as the listings show them.
    SawListing(console.address,titleId,r.listing,r.name);
    if(asked && r.files) AskWith(console,titleId,r.name,o);
    if(!r.files) XboxLog(console,"%s has no saves on it to back up.",game.c_str());
    else if(r.same) XboxLog(console,"the saves of %s are as in their newest backup (%s).",game.c_str(),r.name.c_str());
    else {
        XboxLog(console,"backed up the saves of %s: %d file(s) of %d profile(s), %s.",game.c_str(),r.files,r.profiles,r.name.c_str());
        XboxEvent(console,EventGood,"Saves of "+game+" backed up",std::string("Saves of ")+game+" backed up from "+console.text);
        SyncSoon();
        FollowAllSoon();
    }
    return true;
}

// Saves to back up: a console that got back to Aurora after a game, from
// when, and whether this is the try again after one that failed.
struct SaveJob { DWORD address; std::string game; double at; bool retried; };
std::mutex SaveJobLock;
std::deque<SaveJob> SaveJobs;

void QueueSaves(DWORD address, const std::string& game) {
    Options o=Current();
    if(!o.saveBackup || o.configPath.empty() || game.empty()) return;
    SaveJob job={address,game,Now()+o.saveDelay,false};
    std::lock_guard<std::mutex> hold(SaveJobLock);
    for(size_t i=0;i<SaveJobs.size();++i) if(SaveJobs[i].address==address) { SaveJobs[i]=job; return; }
    SaveJobs.push_back(job);
}

// Whether a backup after a game waits for this console (see FollowStep).
bool SavesQueued(DWORD address) {
    std::lock_guard<std::mutex> hold(SaveJobLock);
    for(size_t i=0;i<SaveJobs.size();++i) if(SaveJobs[i].address==address) return true;
    return false;
}

bool LeftAurora(Console& c);

// Backs up the saves of the game each console played, a little after it is
// back in Aurora (Aurora's FTP server is up then, and the game has written
// its saves). One try more a minute (saveRetry) later if the console
// couldn't be read.
void SaveLoop() {
    for(;;) {
        Sleep(1000);
        SaveJob job;
        job.address=0; job.retried=false;
        {
            std::lock_guard<std::mutex> hold(SaveJobLock);
            std::deque<SaveJob>::iterator due=SaveJobs.begin();
            while(due!=SaveJobs.end() && due->at>Now()) ++due;
            if(due!=SaveJobs.end()) { job=*due; SaveJobs.erase(due); }
        }
        // No backup due: saves following their profile, a console at a time.
        if(!job.address) { FollowStep(); continue; }
        Console* console=ConsoleIfKnown(job.address);
        Options o=Current();
        if(!console || !o.saveBackup || o.configPath.empty()) continue;
        DWORD titleId=0;
        std::vector<IsoFile> games=LatestGames();
        for(size_t i=0;i<games.size() && !titleId;++i) if(games[i].name==job.game) titleId=games[i].titleId;
        if(!titleId) continue;
        // The party wheel's FTP server shows only offline profiles: its
        // backup would miss the others. (A copy to the console goes on
        // meanwhile: a backup only downloads.)
        bool ok=false, wait=ShowsWheel(console->text);
        if(!wait) {
            // Nor waiting while another session has its FTP server (a push,
            // a restore): every other console's backup would wait as well.
            std::unique_lock<std::mutex> ftpHold(FtpLockFor(job.address),std::try_to_lock);
            // Leaving Aurora meanwhile (a game or the wheel started), or off: once it's back.
            wait=!ftpHold.owns_lock() || console->launchedAt!=0 || ShowsWheel(console->text) || LeftAurora(*console);
            if(!wait) {
                Busy busy(console);
                FtpClient ftp(job.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
                saves::Result r; std::string error;
                tasks::Run task("saves","Back up "+WithoutIso(job.game)+"'s saves",TaskWhere(job.address));
                ok=SaveGame(*console,ftp,titleId,WithoutIso(job.game),o,r,error);
                if(!ok) task.Fail(error);
                ftp.Close();
            }
        }
        if(wait) {
            // Again a little later (no try counted), unless the console played
            // another game since. The saves following their profile go on
            // meanwhile, so backups that wait (a console that's off) never
            // hold that up.
            job.at=Now()+5;
            {
                std::lock_guard<std::mutex> hold(SaveJobLock);
                if(!std::any_of(SaveJobs.begin(),SaveJobs.end(),[&](const SaveJob& j) { return j.address==job.address; })) SaveJobs.push_back(job);
            }
            FollowStep();
            continue;
        }
        if(!ok && !job.retried) {
            job.retried=true;
            job.at=Now()+o.saveRetry;
            XboxLog(*console,"tries backing up the saves of %s again in %s.",WithoutIso(job.game).c_str(),Count(int(o.saveRetry+0.5),"second","seconds").c_str());
            std::lock_guard<std::mutex> hold(SaveJobLock);
            SaveJobs.push_back(job);
        }
    }
}

// The save backups, by game, for the dashboard.
void SaveList(web::Reply& out) {
    Options o=Current();
    std::string folder=SavesFolder(o);
    std::vector<saves::Backup> list;
    if(!folder.empty()) list=saves::List(folder);
    std::map<DWORD,std::string> names;
    std::vector<IsoFile> games=LatestGames();
    for(size_t i=0;i<games.size();++i) if(!names.count(games[i].titleId)) names[games[i].titleId]=WithoutIso(games[i].name);
    web::Json j;
    j.Open('{').Set("available",!folder.empty()).Set("on",o.saveBackup).Set("folder",folder).Key("saves").Open('[');
    for(size_t i=0;i<list.size();++i) {
        const saves::Backup& b=list[i];
        char id[9]; snprintf(id,sizeof(id),"%08X",(unsigned)b.titleId);
        std::string game=names.count(b.titleId) ? config::ToUtf8(names[b.titleId]) : std::string(), named;
        std::vector<std::string> profiles;
        // Without reading the saves themselves: a backup can be 100 MB (SSX).
        if(saves::Describe(folder,b.name,named,profiles) && game.empty()) game=named;
        j.Open('{').Set("name",b.name).Set("titleId",std::string(id)).Set("game",game).Set("time",b.time).Set("size",b.size).Key("profiles").Open('[');
        for(size_t p=0;p<profiles.size();++p) j.String(profiles[p]);
        j.Close(']').Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// A console the dashboard names, which has to be in Aurora (its FTP server up).
Console* SaveConsole(const web::Value& v, std::string& error) {
    std::string address;
    Text(v,"address",address);
    DWORD at=inet_addr(address.c_str());
    Console* console=address.empty() || at==INADDR_NONE ? NULL : ConsoleIfKnown(at);
    if(!console) { error="Choose a console that has used NetDisc360."; return NULL; }
    bool playing;
    { std::lock_guard<std::mutex> hold(ConsoleLock); playing=console->connections>0 && !console->mounted.empty() && !console->inAurora; }
    if(playing) { error=std::string(console->text)+" is playing a game. Go back to Aurora first."; return NULL; }
    // The wheel app's FTP server shows only the guests' profiles.
    if(ShowsWheel(console->text)) { error=std::string(console->text)+" shows the party wheel. Go back to Aurora first."; return NULL; }
    return console;
}

// Why the dashboard can't change saves on a console now: a copy writes there
// (see PushMark), and two uploads at once leave files it can't read.
const char CopyingNow[] = "Something is being copied to it. Try once that's done.";

// Backs up the saves of every game of this server that has saves on a console, now.
bool SaveAll(const web::Value& v, web::Reply& out, std::string& error) {
    Options o=Current();
    if(o.configPath.empty()) { error="The settings aren't kept in a file (start NetDisc360 with --config), so there's nowhere to keep saves."; return false; }
    Console* console=SaveConsole(v,error);
    if(!console) return false;
    Busy busy(console);
    std::lock_guard<std::mutex> ftpHold(FtpLockFor(console->address));
    FtpClient ftp(console->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { error=std::string("Can't reach Aurora's FTP server on ")+console->text+": "+ftp.Error(); return false; }
    std::set<DWORD> titles;
    if(!saves::Titles(ftp,titles,error)) { error="Can't read the saves on "+std::string(console->text)+": "+error; return false; }
    int made=0, same=0;
    for(std::set<DWORD>::const_iterator t=titles.begin();t!=titles.end();++t) {
        std::string game=GameOf(*t);
        if(game.empty()) continue;  // Not one of this server's games.
        saves::Result r;
        if(!SaveGame(*console,ftp,*t,game,o,r,error)) return false;
        if(r.files && r.same) ++same;
        else if(r.files) ++made;
    }
    ftp.Close();
    web::Json j;
    j.Open('{').Set("ok",true).Set("made",made).Set("same",same).Close('}');
    out.body=j.Text();
    return true;
}

// Puts a save backup back on a console; the saves there now are backed up
// first. Each profile in it gets just its saves: that profile's other save
// files of the game there go (a newer slot file would stay beside them),
// only once the saves there are safe in that first backup.
bool RestoreSaves(const web::Value& v, std::string& error) {
    Options o=Current();
    std::string name;
    std::map<std::string,std::string> data;
    Text(v,"name",name);
    if(SavesFolder(o).empty() || !saves::Named(name) || !saves::Read(SavesFolder(o),name,data,error)) { error="That save backup isn't there any more."; return false; }
    Console* console=SaveConsole(v,error);
    if(!console) return false;
    DWORD titleId=DWORD(strtoul(name.substr(0,8).c_str(),NULL,16));
    std::string game=GameOf(titleId);
    if(game.empty()) game=name.substr(0,8);
    Busy busy(console);
    std::lock_guard<std::mutex> ftpHold(FtpLockFor(console->address));
    // Written alone: a copy started meanwhile waits for this. Marked once its
    // FTP server is this one's, so no copy waits while this only waits.
    PushMark mark(console->address);
    if(!mark.marked) { error=CopyingNow; return false; }
    FtpClient ftp(console->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { error=std::string("Can't reach Aurora's FTP server on ")+console->text+": "+ftp.Error(); return false; }
    // The backup put back and the one of the saves there now stay, however
    // few backups are kept: the files that go are only in the second.
    std::set<std::string> spare;
    spare.insert(name);
    saves::Result before;
    if(!SaveGame(*console,ftp,titleId,game,o,before,error,std::string(),std::string(),spare)) { error="The saves there now couldn't be backed up first, so nothing was changed: "+error; return false; }
    spare.insert(before.name);
    int files=0;
    std::vector<std::string> put;
    if(!saves::PutFiles(ftp,data,std::string(),files,error,true,&put)) {
        XboxLog(*console,"restoring the saves of %s from %s stopped: %s",game.c_str(),name.c_str(),error.c_str());
        return false;
    }
    // What was put back is these saves from now on, also for the profile's
    // other consoles (FollowConsole takes the newest restored_from as
    // theirs), but only for the profiles it put back (restored_for): the
    // others' saves here may be older than their newest.
    std::string restored;
    for(size_t i=0;i<put.size();++i) restored+=(i ? "," : "")+put[i];
    saves::Result after; std::string ignored;
    SaveGame(*console,ftp,titleId,game,o,after,ignored,"restored_from="+name+"\r\nrestored_for="+restored+"\r\n",std::string(),spare);
    ftp.Close();
    XboxLog(*console,"restored the saves of %s from %s (%d file(s)).",game.c_str(),name.c_str(),files);
    XboxEvent(*console,EventInfo,"Saves of "+game+" restored",std::string("Saves of ")+game+" restored on "+console->text);
    return true;
}

// Saves follow the profile -------------------------------------------------------
//
// The save backups (made here, or synced from other computers) say what each
// profile's newest saves of a game are: those of the newest backup whose
// saves of that profile weren't in an older one (or that a restore put back
// for that profile: restored_from, restored_for). When a console is in
// Aurora, each profile on it is compared with that:
//   - the same: nothing to do;
//   - none there, or saves that are in a backup already (older ones): the
//     newest go on the console, as nothing is lost;
//   - saves that are in no backup: they're backed up. If the newest came
//     from another console or computer, both played since, so the dashboard
//     asks which to keep (a conflict); until then nothing is put on it.
// Profiles not on the console are left alone.
//
// Before that, the games of this server whose saves changed on the console
// since they were last backed up or put there, as the FTP listings show
// (no download), are backed up as after a game here: a game started in
// Aurora (Games on Demand, or installed) ends unseen by this server.

struct SaveConflict {
    std::string address, title, xuid, gamertag, game;
    std::string held;     // The backup of the console's saves (its latest: see SaveGame).
    std::string newest;   // The newest from elsewhere.
    std::string from;     // Where that came from ("console@computer").
    std::string digest;   // SHA-256 of the console's saves of that profile.
};
std::mutex FollowLock;
std::vector<SaveConflict> Conflicts2;              // Under FollowLock; kept in save-conflicts.ini.
std::map<DWORD,std::map<std::string,std::string> > FollowDone;  // Console -> title -> what was checked (under FollowLock).
// Those of FollowDone that tell all about the console's saves of a game of
// this server (see Followed): kept in save-followed.ini, so a start doesn't
// download them again to compare (under FollowLock).
std::map<DWORD,std::map<std::string,std::string> > FollowKept;
std::set<DWORD> FollowAsked;                        // Consoles to check (under FollowLock).
// What a console's saves of a game looked like in the FTP listings (see
// saves::Listings) when they were last backed up or put there, and the
// newest backup of that game then; known false: no backup from that console
// says (looked at once since the start).
struct SavesLook { bool known; std::string listing, newest; };
std::map<DWORD,std::map<DWORD,SavesLook> > SaveListed;  // Console -> title (under FollowLock).
// A game whose saves on a console couldn't be backed up or read while the
// console answered (over 256 MB, a file it won't hand out, no room here):
// their listing then, and when. Not tried again until they change or
// SaveFailWaitSeconds went by, so such a game neither downloads its saves
// every minute nor keeps the other games' saves from following.
struct SavesFailed { std::string listing; double at; };
std::map<DWORD,std::map<DWORD,SavesFailed> > SaveFailed;  // Console -> title (under FollowLock).
const double SaveFailWaitSeconds = 3600;

std::set<std::string> ConflictBackups() {
    std::set<std::string> names;
    std::lock_guard<std::mutex> hold(FollowLock);
    for(size_t i=0;i<Conflicts2.size();++i) { names.insert(Conflicts2[i].held); names.insert(Conflicts2[i].newest); }
    return names;
}

// Why backup name can't be deleted now (a choice waiting on the dashboard
// needs it), or "".
std::string ConflictNeeds(const std::string& name) {
    std::lock_guard<std::mutex> hold(FollowLock);
    for(size_t i=0;i<Conflicts2.size();++i) {
        const SaveConflict& c=Conflicts2[i];
        if(c.held!=name && c.newest!=name) continue;
        std::string who=c.gamertag.empty() ? c.xuid : c.gamertag;
        return "Choose which of "+who+"'s saves of "+c.game+" to keep first (under Game saves): this backup holds one of them.";
    }
    return std::string();
}

void SawListing(DWORD address, DWORD titleId, const std::string& listing, const std::string& newest) {
    std::lock_guard<std::mutex> hold(FollowLock);
    SavesLook& l=SaveListed[address][titleId];
    l.known=true; l.listing=listing; l.newest=newest;
    SaveFailed[address].erase(titleId);
}

// Whether a game's saves on a console failed as they're listed now, a
// while ago at most (see SaveFailed).
bool FailedBefore(DWORD address, DWORD titleId, const std::string& listing) {
    std::lock_guard<std::mutex> hold(FollowLock);
    std::map<DWORD,SavesFailed>& titles=SaveFailed[address];
    std::map<DWORD,SavesFailed>::const_iterator f=titles.find(titleId);
    return f!=titles.end() && f->second.listing==listing && Now()-f->second.at<SaveFailWaitSeconds;
}

// After a game's saves on a console failed: whether the console still
// answers, so it was that game's (kept in SaveFailed, and the other games go
// on); false if it doesn't (all of it is tried again a minute later).
bool OnlyThatGame(const Console& console, FtpClient& ftp, DWORD titleId, const std::string& listing) {
    std::vector<std::string> on;
    std::string error;
    if(!saves::ProfilesOn(ftp,on,error)) return false;
    std::lock_guard<std::mutex> hold(FollowLock);
    SavesFailed& f=SaveFailed[console.address][titleId];
    f.listing=listing; f.at=Now();
    return true;
}

std::string HereName(const Options& o) { return o.syncName.empty() ? ComputerName() : o.syncName; }

// The newest backup of a game from any console, or "".
std::string NewestBackup(const std::string& folder, DWORD titleId) {
    std::vector<saves::Backup> list=saves::List(folder);
    for(size_t i=0;i<list.size();++i) if(list[i].titleId==titleId) return list[i].name;
    return std::string();
}

// How a console's saves of a game looked when last backed up or put there
// (see SaveListed): as seen since the start, else as the newest backup from
// that console says. False if neither knows.
bool ListedBefore(const Console& console, const Options& o, DWORD titleId, SavesLook& out) {
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        std::map<DWORD,SavesLook>& titles=SaveListed[console.address];
        std::map<DWORD,SavesLook>::const_iterator l=titles.find(titleId);
        if(l!=titles.end()) { out=l->second; return out.known; }
    }
    out.known=false; out.listing.clear(); out.newest.clear();
    std::string folder=SavesFolder(o), computer=HereName(o);
    std::vector<saves::Backup> list=saves::List(folder);
    for(size_t i=0;i<list.size() && !out.known;++i) {
        std::string ini;
        if(list[i].titleId!=titleId || !saves::IniOf(folder,list[i].name,ini) ||
           saves::IniValue(ini,"console")!=console.text || saves::IniValue(ini,"computer")!=computer) continue;
        out.known=true; out.listing=saves::IniValue(ini,"listing"); out.newest=list[i].name;
    }
    std::lock_guard<std::mutex> hold(FollowLock);
    SaveListed[console.address][titleId]=out;
    return out.known;
}

// How a console's saves of a game look now, just put there from backups:
// kept as their listing (see SaveListed). "" if they couldn't be listed.
std::string ListedNow(const Console& console, FtpClient& ftp, const Options& o, DWORD titleId) {
    std::set<DWORD> one;
    one.insert(titleId);
    std::map<DWORD,std::string> now;
    std::string error;
    if(!saves::Listings(ftp,one,now,error)) return std::string();
    SawListing(console.address,titleId,now[titleId],NewestBackup(SavesFolder(o),titleId));
    return now[titleId];
}

std::string ConflictsPath(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"save-conflicts.ini"; }

// Held while save-conflicts.ini or save-followed.ini is made and written, so
// two threads writing one at once (through the same .new file) leave the
// latest in it.
std::mutex SaveFilesLock;

void SaveConflicts(const Options& o) {
    std::string text, path=ConflictsPath(o);
    if(path.empty()) return;
    std::lock_guard<std::mutex> writing(SaveFilesLock);
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        for(size_t i=0;i<Conflicts2.size();++i) {
            const SaveConflict& c=Conflicts2[i];
            text+=c.address+"|"+c.title+"|"+c.xuid+"|"+c.held+"|"+c.newest+"|"+c.digest+"|"+c.from+"|"+c.gamertag+"|"+c.game+"\n";
        }
    }
    config::WriteFile(path,text,false);
}

bool AddAsked(const Console& console, DWORD titleId, std::string& list) {
    char title[9]; snprintf(title,sizeof(title),"%08X",(unsigned)titleId);
    bool any=false;
    std::lock_guard<std::mutex> hold(FollowLock);
    for(size_t i=0;i<Conflicts2.size();++i) {
        const SaveConflict& c=Conflicts2[i];
        if(c.address!=console.text || c.title!=title) continue;
        any=true;
        if(!Names(list,c.xuid)) list+=(list.empty() ? "" : ",")+c.xuid;
    }
    return any;
}

void AskWith(const Console& console, DWORD titleId, const std::string& name, const Options& o) {
    char title[9]; snprintf(title,sizeof(title),"%08X",(unsigned)titleId);
    bool changed=false;
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        for(size_t i=0;i<Conflicts2.size();++i) {
            SaveConflict& c=Conflicts2[i];
            if(c.address!=console.text || c.title!=title || c.held==name) continue;
            c.held=name;
            changed=true;
        }
    }
    if(changed) SaveConflicts(o);
}

void LoadConflicts(const Options& o) {
    std::string text, path=ConflictsPath(o);
    if(path.empty() || !config::ReadFile(path,text,1<<20)) return;
    std::vector<SaveConflict> all;
    for(size_t at=0;at<text.size();) {
        size_t end=text.find('\n',at); if(end==std::string::npos) end=text.size();
        std::string line=text.substr(at,end-at); at=end+1;
        std::vector<std::string> f;
        for(size_t from=0;;) {
            size_t bar=line.find('|',from);
            f.push_back(line.substr(from,bar==std::string::npos ? std::string::npos : bar-from));
            if(bar==std::string::npos || f.size()==8) { if(bar!=std::string::npos) f.push_back(line.substr(bar+1)); break; }
            from=bar+1;
        }
        if(f.size()<9) continue;
        SaveConflict c={f[0],f[1],f[2],f[7],f[8],f[3],f[4],f[6],f[5]};
        all.push_back(c);
    }
    std::lock_guard<std::mutex> hold(FollowLock);
    Conflicts2.swap(all);
}

std::string FollowedPath(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"save-followed.ini"; }
// save-followed.ini's first line: one checked by other rules (an older
// server's) is checked anew.
const char FollowedRules[] = "rules=2";

// FollowKept into save-followed.ini: "<console>|<title>|<what was checked>" a line.
void SaveFollowed(const Options& o) {
    std::string text=std::string(FollowedRules)+"\n", path=FollowedPath(o);
    if(path.empty()) return;
    std::lock_guard<std::mutex> writing(SaveFilesLock);
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        for(std::map<DWORD,std::map<std::string,std::string> >::const_iterator c=FollowKept.begin();c!=FollowKept.end();++c) {
            char address[16]; AddressText(c->first,address,sizeof(address));
            for(std::map<std::string,std::string>::const_iterator t=c->second.begin();t!=c->second.end();++t)
                text+=std::string(address)+"|"+t->first+"|"+t->second+"\n";
        }
    }
    config::WriteFile(path,text,false);
}

void LoadFollowed(const Options& o) {
    std::string text, path=FollowedPath(o);
    if(path.empty() || !config::ReadFile(path,text,1<<20)) return;
    std::map<DWORD,std::map<std::string,std::string> > kept;
    for(size_t at=0;at<text.size();) {
        size_t end=text.find('\n',at); if(end==std::string::npos) end=text.size();
        std::string line=text.substr(at,end-at);
        if(!line.empty() && line[line.size()-1]=='\r') line.erase(line.size()-1);
        if(!at && line!=FollowedRules) return;
        at=end+1;
        size_t bar=line.find('|'), next=bar==std::string::npos ? bar : line.find('|',bar+1);
        if(next==std::string::npos) continue;
        DWORD address=inet_addr(line.substr(0,bar).c_str());
        if(address==INADDR_NONE || !address) continue;
        kept[address][line.substr(bar+1,next-bar-1)]=line.substr(next+1);
    }
    std::lock_guard<std::mutex> hold(FollowLock);
    FollowKept=kept;
    for(std::map<DWORD,std::map<std::string,std::string> >::const_iterator c=kept.begin();c!=kept.end();++c)
        FollowDone[c->first].insert(c->second.begin(),c->second.end());
}

// A game looked at on a console (see FollowConsole): not again until what
// was checked changes. whole: checked tells all about its saves there (the
// backups, the profiles and the listing of a game of this server's), and
// all of them as listed so are in backups, so it's kept for the next start
// too (see KeptAsListed).
void Followed(DWORD address, const std::string& title, const std::string& checked, bool whole, const Options& o) {
    bool changed;
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        FollowDone[address][title]=checked;
        if(whole && !checked.empty()) {
            std::string& kept=FollowKept[address][title];
            changed=kept!=checked;
            kept=checked;
        } else {
            std::map<DWORD,std::map<std::string,std::string> >::iterator c=FollowKept.find(address);
            changed=c!=FollowKept.end() && c->second.erase(title)>0;
        }
    }
    if(changed) SaveFollowed(o);
}

// Whether the follow found all of a console's saves of a game in backups as
// they're listed now (see Followed), such as saves it put there: kept over a
// start, unlike SaveListed.
bool KeptAsListed(DWORD address, DWORD titleId, const std::string& listing) {
    char title[9]; snprintf(title,sizeof(title),"%08X",(unsigned)titleId);
    const std::string end="|"+listing;
    std::lock_guard<std::mutex> hold(FollowLock);
    std::map<DWORD,std::map<std::string,std::string> >::const_iterator c=FollowKept.find(address);
    if(c==FollowKept.end()) return false;
    std::map<std::string,std::string>::const_iterator t=c->second.find(title);
    return t!=c->second.end() && t->second.size()>=end.size() && !t->second.compare(t->second.size()-end.size(),end.size(),end);
}

// Every console's saves are looked at anew, also after a restart.
void ForgetFollowed(const Options& o) {
    { std::lock_guard<std::mutex> hold(FollowLock); FollowDone.clear(); FollowKept.clear(); }
    SaveFollowed(o);
}

void FollowSoon(DWORD address) { std::lock_guard<std::mutex> hold(FollowLock); FollowAsked.insert(address); }
void FollowAllSoon() {
    std::vector<Console*> consoles=AllConsoles();
    std::lock_guard<std::mutex> hold(FollowLock);
    for(size_t i=0;i<consoles.size();++i) FollowAsked.insert(consoles[i]->address);
}

// Whether a console is in a game or off, so its FTP server isn't there.
bool LeftAurora(Console& c) {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    return (c.connections>0 && !c.mounted.empty() && !c.inAurora) || c.offline;
}
// Whether a console can be read now: it answers and is in Aurora, not in a game.
bool InAuroraNow(Console& c) {
    return !LeftAurora(c) && (c.answers || c.inAurora);
}

// Where a backup's saves came from, by its save.ini ("console@computer"),
// and as the log says it ("" is a backup made before backups said).
std::string FromIn(const std::string& ini) {
    std::string console=saves::IniValue(ini,"console"), computer=saves::IniValue(ini,"computer");
    return console.empty() ? std::string() : console+"@"+computer;
}
std::string PlaceOf(const std::string& from) { return from.empty() ? std::string("an older backup") : from; }

// What the follow needs of a save backup, read once (a backup never changes
// once written, and SSX's are over 100 MB): its save.ini, and the digest of
// each profile's saves in it (SHA-256 of saves::ProfileSaves), by XUID.
struct BackupFacts { std::string ini; std::map<std::string,std::string> digests; };
std::mutex FactsLock;
std::map<std::string,BackupFacts> FactsCache;  // By folder and name (under FactsLock).

bool FactsOf(const std::string& folder, const std::string& name, BackupFacts& out) {
    const std::string key=folder+"|"+name;
    {
        std::lock_guard<std::mutex> hold(FactsLock);
        std::map<std::string,BackupFacts>::const_iterator f=FactsCache.find(key);
        if(f!=FactsCache.end()) { out=f->second; return true; }
    }
    std::map<std::string,std::string> files;
    std::string error;
    if(!saves::Read(folder,name,files,error)) return false;
    BackupFacts facts;
    facts.ini=files["save.ini"];
    std::set<std::string> profiles;
    for(std::map<std::string,std::string>::const_iterator f=files.begin();f!=files.end();++f) {
        size_t slash=f->first.find('/');
        if(slash==std::string::npos) continue;
        std::string xuid=f->first.substr(0,slash);
        for(size_t c=0;c<xuid.size();++c) xuid[c]=char(toupper((unsigned char)xuid[c]));
        profiles.insert(xuid);
    }
    for(std::set<std::string>::const_iterator p=profiles.begin();p!=profiles.end();++p) {
        std::string mine=saves::ProfileSaves(files,*p);
        if(!mine.empty()) facts.digests[*p]=web::Sha256Hex(mine);
    }
    std::lock_guard<std::mutex> hold(FactsLock);
    FactsCache[key]=facts;
    out=facts;
    return true;
}
bool FactsKnown(const std::string& folder, const std::string& name) {
    std::lock_guard<std::mutex> hold(FactsLock);
    return FactsCache.count(folder+"|"+name)>0;
}

// A game's backups (names, oldest first) as what was checked of a console
// says them (see FollowDone): the newest, and a digest of all their names,
// so one that comes in with an older name (synced from another computer)
// or one that goes gets the game looked at again too.
std::string BackupsKey(const std::vector<std::string>& names) {
    std::string all;
    for(size_t i=0;i<names.size();++i) all+=names[i]+"\n";
    return (names.empty() ? std::string() : names.back())+"+"+web::Sha256Hex(all).substr(0,16);
}

// The backup of a game (names: its backups, oldest first) that Take made of
// console from this computer when its saves were listed as listed: its saves
// there are just those still, so comparing them needs no download. Not a
// copy a choice made (restored_from=), which holds one profile's. "" if none.
std::string BackupListed(const Console& console, const Options& o, const std::string& folder,
                         const std::vector<std::string>& names, const std::string& listed) {
    const std::string computer=HereName(o);
    for(size_t i=names.size();i-->0;) {
        BackupFacts f;
        if(FactsOf(folder,names[i],f) && saves::IniValue(f.ini,"listing")==listed && saves::IniValue(f.ini,"console")==console.text &&
           saves::IniValue(f.ini,"computer")==computer && saves::IniValue(f.ini,"restored_from").empty()) return names[i];
    }
    return std::string();
}

// How a look at a console's saves went: checked; couldn't read it (asked
// again later); or not now: another session has its FTP server, a copy
// writes there, or it's leaving Aurora (it stays asked for, and the next
// console goes first).
enum FollowResult { FollowChecked, FollowUnread, FollowNotNow };

// Checks every profile on console against the backups (see above).
FollowResult FollowConsole(Console& console) {
    Options o=Current();
    std::string folder=SavesFolder(o);
    if(!o.saveBackup || folder.empty()) return FollowChecked;
    std::set<DWORD> library;  // This server's games: their saves are looked at.
    {
        std::vector<IsoFile> games=LatestGames();
        for(size_t i=0;i<games.size();++i) if(games[i].titleId) library.insert(games[i].titleId);
    }
    if(library.empty() && (!o.saveFollow || saves::List(folder).empty())) return FollowChecked;
    const std::string here=std::string(console.text)+"@"+HereName(o);
    std::set<std::string> prefilled;  // Backups read (or tried) before its FTP server was taken.
    if(o.saveFollow) {
        // What the backups say is read before its FTP server is taken (once
        // each, see FactsOf), for each game not checked with these backups.
        std::vector<saves::Backup> all=saves::List(folder);
        std::map<std::string,std::string> done;
        {
            std::lock_guard<std::mutex> hold(FollowLock);
            std::map<DWORD,std::map<std::string,std::string> >::const_iterator d=FollowDone.find(console.address);
            if(d!=FollowDone.end()) done=d->second;
        }
        std::map<DWORD,std::vector<std::string> > names;  // Oldest first (all is newest first).
        std::set<std::string> there;
        for(size_t i=all.size();i-->0;) {
            names[all[i].titleId].push_back(all[i].name);
            there.insert(folder+"|"+all[i].name);
        }
        {
            // Those of backups deleted since are forgotten.
            std::lock_guard<std::mutex> hold(FactsLock);
            for(std::map<std::string,BackupFacts>::iterator f=FactsCache.lower_bound(folder+"|");f!=FactsCache.end() && !f->first.compare(0,folder.size()+1,folder+"|");)
                if(!there.count(f->first)) FactsCache.erase(f++);
                else ++f;
        }
        for(std::map<DWORD,std::vector<std::string> >::const_iterator t=names.begin();t!=names.end();++t) {
            char title[9]; snprintf(title,sizeof(title),"%08X",(unsigned)t->first);
            std::map<std::string,std::string>::const_iterator d=done.find(title);
            const std::string key=BackupsKey(t->second)+"|";
            if(d!=done.end() && !d->second.compare(0,key.size(),key)) continue;
            for(size_t b=0;b<t->second.size();++b) {
                BackupFacts f;
                FactsOf(folder,t->second[b],f);
                prefilled.insert(t->second[b]);
            }
        }
    }
    // Not waiting while another session has its FTP server (a push, a
    // restore): the other consoles' saves would wait too.
    std::unique_lock<std::mutex> ftpHold(FtpLockFor(console.address),std::try_to_lock);
    if(!ftpHold.owns_lock()) return FollowNotNow;
    // A game or the party wheel started meanwhile: once it's back.
    if(console.launchedAt!=0 || ShowsWheel(console.text) || !InAuroraNow(console)) return FollowNotNow;
    Busy busy(&console);
    FtpClient ftp(console.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    std::vector<std::string> on;
    std::string error;
    if(!ftp.Open() || !saves::ProfilesOn(ftp,on,error)) return FollowUnread;
    std::string profiles;
    for(size_t i=0;i<on.size();++i) profiles+=on[i]+",";
    // Saves that changed with no game seen ending: backed up (see above).
    // Only the listings are read, so this costs the console little.
    std::map<DWORD,std::string> listings;
    std::map<DWORD,std::string> first;  // Games that had no backup at all, backed up from it just now: that backup.
    if(!library.empty() && !saves::Listings(ftp,library,listings,error)) { XboxLog(console,"couldn't look at its saves: %s",error.c_str()); return FollowUnread; }
    for(std::map<DWORD,std::string>::const_iterator l=listings.begin();l!=listings.end();++l) {
        // Saves that failed as they're listed now wait (see SaveFailed).
        if(FailedBefore(console.address,l->first,l->second)) continue;
        SavesLook was;
        bool known=ListedBefore(console,o,l->first,was);
        if(known && was.listing==l->second) continue;
        // Nor saves the follow found all in backups as they're listed now,
        // such as the newest it put there before a restart.
        if(o.saveFollow && KeptAsListed(console.address,l->first,l->second)) continue;
        // Played on from the newest saves (no newer backup came since these
        // were last backed up or put here), or no backup of the game yet:
        // backed up as after a game here. Else another console may have
        // played since too: the follow below backs them up and asks.
        std::string newest=NewestBackup(folder,l->first);
        if(o.saveFollow && !newest.empty() && !(known && was.newest==newest)) continue;
        std::string game=GameOf(l->first);
        if(known) XboxLog(console,"the saves of %s on it changed since their last backup (played in Aurora?), so they're backed up.",game.c_str());
        else XboxLog(console,"the saves of %s on it have no backup yet, so they're backed up.",game.c_str());
        saves::Result r;
        if(!SaveGame(console,ftp,l->first,game,o,r,error)) {
            if(!OnlyThatGame(console,ftp,l->first,l->second)) return FollowUnread;
        } else if(newest.empty() && r.files && !r.same) first[l->first]=r.name;
    }
    std::vector<saves::Backup> list;
    if(o.saveFollow) list=saves::List(folder);
    if(list.empty()) { ftp.Close(); return FollowChecked; }
    std::map<DWORD,std::vector<std::string> > byTitle;  // Oldest first.
    for(size_t i=list.size();i-->0;) byTitle[list[i].titleId].push_back(list[i].name);
    bool changed=false, lookAgain=false;
    for(std::map<DWORD,std::vector<std::string> >::const_iterator t=byTitle.begin();t!=byTitle.end();++t) {
        char title[9]; snprintf(title,sizeof(title),"%08X",(unsigned)t->first);
        // A game of this server is looked at again when its saves here changed.
        const bool ours=library.count(t->first)>0;
        std::map<DWORD,std::string>::const_iterator l=listings.find(t->first);
        std::string listed=l==listings.end() ? std::string() : l->second;
        const std::string key=BackupsKey(t->second);
        std::string checked=key+"|"+profiles+"|"+listed;
        {
            std::lock_guard<std::mutex> hold(FollowLock);
            std::map<DWORD,std::map<std::string,std::string> >::const_iterator d=FollowDone.find(console.address);
            if(d!=FollowDone.end() && d->second.count(title) && d->second.find(title)->second==checked) continue;
        }
        if(FailedBefore(console.address,t->first,listed)) continue;
        // Its only backup was just made of these saves: there's nothing to
        // put on it or ask about, nor to download again to compare.
        std::map<DWORD,std::string>::const_iterator made=first.find(t->first);
        if(made!=first.end() && t->second.size()==1 && t->second[0]==made->second) { Followed(console.address,title,checked,ours && !listed.empty(),o); continue; }
        // Backups not read before its FTP server was taken (a start forgot
        // them, or one was just made above): read before its next look,
        // which comes right after this one, not while the console waits.
        bool unread=false;
        for(size_t b=0;b<t->second.size() && !unread;++b) unread=!prefilled.count(t->second[b]) && !FactsKnown(folder,t->second[b]);
        if(unread) {
            { std::lock_guard<std::mutex> hold(FollowLock); FollowDone[console.address].erase(title); }
            lookAgain=true;
            continue;
        }
        // Each profile's newest saves of this game, and every saves it had.
        struct Newest { std::string name, digest, from, ini; std::set<std::string> seen; };
        std::map<std::string,Newest> newest;
        for(size_t b=0;b<t->second.size();++b) {
            BackupFacts f;
            if(!FactsOf(folder,t->second[b],f)) continue;
            const std::string restoredFor=saves::IniValue(f.ini,"restored_for"), heldFor=saves::IniValue(f.ini,"held");
            bool restored=!saves::IniValue(f.ini,"restored_from").empty();
            for(size_t p=0;p<on.size();++p) {
                std::map<std::string,std::string>::const_iterator mine=f.digests.find(on[p]);
                if(mine==f.digests.end()) continue;
                Newest& n=newest[on[p]];
                const std::string& digest=mine->second;
                // Held only for the profiles a question was about (see
                // SaveGame; all in it for held=1), and a restore makes these
                // the newest only for the profiles it put back (all in it, for
                // a backup that doesn't say).
                bool held=heldFor=="1" || Names(heldFor,on[p]);
                bool putBack=restored && (restoredFor.empty() || Names(restoredFor,on[p]));
                if(!held && (!n.seen.count(digest) || putBack)) { n.name=t->second[b]; n.digest=digest; n.from=FromIn(f.ini); n.ini=f.ini; }
                n.seen.insert(digest);
            }
        }
        if(newest.empty() && (!ours || listed.empty())) { Followed(console.address,title,checked,false,o); continue; }
        std::string game=GameOf(t->first);
        if(game.empty()) game=title;
        std::vector<std::string> push;
        std::vector<SaveConflict> found;
        bool backUp=false, asked=false;
        // What's to do, by each profile's saves there (by digest): the
        // newest put on it (push), its saves backed up (backUp), the
        // dashboard asking which to keep (found), or nothing while a
        // question waits (asked).
        auto decide=[&](const std::map<std::string,std::string>& there) {
            push.clear(); found.clear(); backUp=false; asked=false;
            // A profile's saves here that no backup has any of: backed up, there's nothing to ask.
            for(size_t p=0;p<on.size();++p) if(!newest.count(on[p]) && there.count(on[p])) backUp=true;
            for(std::map<std::string,Newest>::iterator n=newest.begin();n!=newest.end();++n) {
                if(n->second.name.empty()) continue;  // Only held backups of it.
                std::map<std::string,std::string>::const_iterator mine=there.find(n->first);
                std::string digest=mine==there.end() ? std::string() : mine->second;
                if(digest==n->second.digest) continue;
                {
                    // Asked already: wait for the answer.
                    std::lock_guard<std::mutex> hold(FollowLock);
                    bool open=false;
                    for(size_t i=0;i<Conflicts2.size() && !open;++i)
                        open=Conflicts2[i].address==console.text && Conflicts2[i].title==title && Conflicts2[i].xuid==n->first;
                    if(open) { asked=true; continue; }
                }
                if(digest.empty() || n->second.seen.count(digest)) { push.push_back(n->first); continue; }
                backUp=true;
                // The newest came from somewhere else, or from a backup that
                // doesn't say where (made before backups said): both played
                // since, maybe, so the dashboard asks.
                if(n->second.from!=here) {
                    SaveConflict c;
                    c.address=console.text; c.title=title; c.xuid=n->first; c.game=config::ToUtf8(game);
                    c.gamertag=saves::IniValue(n->second.ini,"profile_"+n->first); c.newest=n->second.name; c.from=n->second.from; c.digest=digest;
                    found.push_back(c);
                }
            }
        };
        // Saves listed as they were when a backup was made of them here are
        // taken for that backup's, with no download, but only to tell that
        // there's nothing to do: a listing is sizes and times to the minute,
        // so before anything is put over them or backed up, the saves
        // themselves are downloaded and compared.
        std::string same=ours && !listed.empty() ? BackupListed(console,o,folder,t->second,listed) : std::string();
        BackupFacts sameFacts;
        const bool byListing=!same.empty() && FactsOf(folder,same,sameFacts);
        if(byListing) decide(sameFacts.digests);
        if(!byListing || backUp || !push.empty()) {
            std::map<std::string,std::string> files, there;
            if(!saves::Collect(ftp,t->first,files,error)) {
                XboxLog(console,"couldn't read the saves of %s to compare: %s",title,error.c_str());
                if(!OnlyThatGame(console,ftp,t->first,listed)) return FollowUnread;
                continue;
            }
            for(size_t p=0;p<on.size();++p) {
                std::string mine=saves::ProfileSaves(files,on[p]);
                if(!mine.empty()) there[on[p]]=web::Sha256Hex(mine);
            }
            decide(there);
        }
        // The newest go on first, so the backup below has them as the
        // console does (its listing= then tells nothing changed since). They
        // touch only profiles whose saves there are in a backup already, or
        // that have none.
        if(!push.empty()) {
            // Written alone: a copy to it goes first, and one started now waits.
            PushMark mark(console.address);
            if(!mark.marked) return FollowNotNow;
            std::map<std::string,std::map<std::string,std::string> > read;  // Backups read, by name.
            for(size_t i=0;i<push.size();++i) {
                Newest& n=newest[push[i]];
                if(!read.count(n.name) && !saves::Read(folder,n.name,read[n.name],error)) {
                    read.erase(n.name);
                    XboxLog(console,"couldn't put the newer saves of %s on it: %s",game.c_str(),error.c_str());
                    return FollowUnread;
                }
                int written=0;
                // Just the newest: the profile's other files there are older saves, in a backup already.
                if(!saves::PutFiles(ftp,read[n.name],push[i],written,error,true)) { XboxLog(console,"couldn't put the newer saves of %s on it: %s",game.c_str(),error.c_str()); return FollowUnread; }
                std::string who=saves::IniValue(n.ini,"profile_"+push[i]);
                if(who.empty()) who=push[i];
                XboxLog(console,"put %s's newest saves of %s on it (%s, %d file(s)).",who.c_str(),game.c_str(),n.name.c_str(),written);
                XboxEvent(console,EventGood,"Saves of "+game+" brought over",who+"'s newest saves of "+game+" are on "+console.text+" now");
            }
        }
        if(backUp) {
            saves::Result r;
            // Held for the profiles about to be asked about (see SaveGame),
            // and the newest the question offers stay however few are kept.
            std::string hold;
            std::set<std::string> spare;
            for(size_t i=0;i<found.size();++i) { hold+=(i ? "," : "")+found[i].xuid; spare.insert(found[i].newest); }
            if(!SaveGame(console,ftp,t->first,game,o,r,error,std::string(),hold,spare)) {
                // As listed with what was put there, it failed (see SaveFailed).
                if(!push.empty() && ours) listed=ListedNow(console,ftp,o,t->first);
                if(!OnlyThatGame(console,ftp,t->first,listed)) return FollowUnread;
                continue;
            }
            for(size_t i=0;i<found.size();++i) found[i].held=r.name;
            changed=true;
        }
        if(!found.empty()) {
            {
                std::lock_guard<std::mutex> hold(FollowLock);
                Conflicts2.insert(Conflicts2.end(),found.begin(),found.end());
            }
            SaveConflicts(o);
            for(size_t i=0;i<found.size();++i) {
                std::string who=found[i].gamertag.empty() ? found[i].xuid : found[i].gamertag;
                std::string from=PlaceOf(found[i].from);
                XboxLog(console,"%s's saves of %s here differ from the newest from %s: both kept; the dashboard asks which to keep.",who.c_str(),game.c_str(),from.c_str());
                XboxEvent(console,EventWarning,"Which saves of "+game+"?",who+"'s saves of "+game+" on "+console.text+" differ from the newest from "+from+". Both are kept: choose which to use under Settings, Backups.");
            }
        }
        // Its saves as they look now, all in backups (put there, the same as
        // the newest, or backed up): a change later is a game played on them.
        if(ours) {
            if(!push.empty()) listed=ListedNow(console,ftp,o,t->first);
            else if(!backUp && !asked) SawListing(console.address,t->first,listed,t->second.back());
            checked=key+"|"+profiles+"|"+listed;
        }
        // A backup made here changes the newest: checked again next time.
        // Kept over a start only with no question waiting: then all its
        // saves there are in backups as listed (see KeptAsListed).
        Followed(console.address,title,backUp ? std::string() : checked,ours && !listed.empty() && !asked,o);
    }
    ftp.Close();
    if(changed) SyncSoon();
    if(lookAgain) FollowSoon(console.address);
    return FollowChecked;
}

// The dashboard's answer to a conflict: keep "console" (its saves become the
// newest everywhere) or "other" (the newest go on the console; its own stay
// in their backup).
bool ResolveConflict(const web::Value& v, std::string& error) {
    Options o=Current();
    std::string address, title, xuid, keep;
    Text(v,"address",address); Text(v,"title",title); Text(v,"xuid",xuid); Text(v,"keep",keep);
    SaveConflict c;
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        size_t i=0;
        while(i<Conflicts2.size() && !(Conflicts2[i].address==address && Conflicts2[i].title==title && Conflicts2[i].xuid==xuid)) ++i;
        if(i==Conflicts2.size()) { error="That was settled already."; return false; }
        c=Conflicts2[i];
    }
    std::string folder=SavesFolder(o);
    if(keep=="console") {
        std::string made;
        // Only this profile's saves, made the newest for it alone: the other
        // profiles' in that backup may be older than their newest by now.
        if(!saves::Copy(folder,c.held,"held","restored_from="+c.held+"\r\nrestored_for="+c.xuid+"\r\n",c.xuid,made,error)) return false;
        Log("Saves of %s: keeping the ones from %s (%s), for every console.",c.game.c_str(),c.address.c_str(),made.c_str());
    } else if(keep=="other") {
        DWORD at=inet_addr(c.address.c_str()), titleId=DWORD(strtoul(c.title.c_str(),NULL,16));
        Console* console=at==INADDR_NONE ? NULL : ConsoleIfKnown(at);
        if(!console || !InAuroraNow(*console)) { error="Turn on "+c.address+" and go to Aurora first, so its saves can be changed."; return false; }
        // The wheel app's FTP server shows only the guests' profiles.
        if(ShowsWheel(console->text)) { error=c.address+" shows the party wheel. Go back to Aurora first."; return false; }
        std::map<std::string,std::string> files;
        if(!saves::Read(folder,c.newest,files,error)) return false;
        std::string game=GameOf(titleId);
        if(game.empty()) game=c.title;
        Busy busy(console);
        std::lock_guard<std::mutex> ftpHold(FtpLockFor(console->address));
        // Written alone: a copy started meanwhile waits for this (marked once
        // its FTP server is this one's, as in RestoreSaves).
        PushMark mark(console->address);
        if(!mark.marked) { error=CopyingNow; return false; }
        FtpClient ftp(console->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
        if(!ftp.Open()) { error=std::string("Can't reach Aurora's FTP server on ")+console->text+": "+ftp.Error(); return false; }
        // Its saves now are kept first (held for the profile, as the question
        // is still open, so they don't become its newest), in case it played
        // since they were: only the chosen ones stay there.
        saves::Result r;
        if(!SaveGame(*console,ftp,titleId,game,o,r,error)) { error="The saves there now couldn't be backed up first, so nothing was changed: "+error; return false; }
        int written=0;
        if(!saves::PutFiles(ftp,files,c.xuid,written,error,true)) return false;
        ListedNow(*console,ftp,o,titleId);
        ftp.Close();
        const std::string kept=r.files ? r.name : c.held;
        XboxLog(*console,"put the saves of %s from %s on it, as chosen (its own are kept in %s).",c.game.c_str(),PlaceOf(c.from).c_str(),kept.c_str());
    } else { error="Choose which saves to keep."; return false; }
    {
        std::lock_guard<std::mutex> hold(FollowLock);
        for(size_t i=0;i<Conflicts2.size();++i)
            if(Conflicts2[i].address==address && Conflicts2[i].title==title && Conflicts2[i].xuid==xuid) { Conflicts2.erase(Conflicts2.begin()+i); break; }
    }
    SaveConflicts(o);
    ForgetFollowed(o);
    FollowAllSoon();
    SyncSoon();
    return true;
}

void ConflictsJson(web::Json& j) {
    std::lock_guard<std::mutex> hold(FollowLock);
    j.Key("saveConflicts").Open('[');
    for(size_t i=0;i<Conflicts2.size();++i) {
        const SaveConflict& c=Conflicts2[i];
        j.Open('{').Set("address",c.address).Set("title",c.title).Set("xuid",c.xuid).Set("gamertag",c.gamertag).Set("game",c.game)
         .Set("held",c.held).Set("newest",c.newest).Set("from",c.from).Close('}');
    }
    j.Close(']');
}

// Checks the consoles asked for, one at a time, between save backups: a
// console stays asked for until it's in Aurora. Once a minute, consoles not
// checked yet (new ones, and all after a start) are asked for.
void FollowStep() {
    static double lookedAt=-1e9, allAt=-1e9;
    if(Now()-lookedAt>60) {
        lookedAt=Now();
        // Every 10 minutes all of them: a profile put on a console since (by
        // hand, or by a party) gets its saves too, and saves a game started
        // in Aurora wrote are backed up. Games already checked with the same
        // profiles and saves cost a look at the FTP listings, no download.
        bool all=Now()-allAt>600;
        if(all) allAt=Now();
        std::vector<Console*> consoles=AllConsoles();
        std::lock_guard<std::mutex> hold(FollowLock);
        for(size_t i=0;i<consoles.size();++i) if(all || !FollowDone.count(consoles[i]->address)) FollowAsked.insert(consoles[i]->address);
    }
    std::vector<DWORD> asked;
    { std::lock_guard<std::mutex> hold(FollowLock); asked.assign(FollowAsked.begin(),FollowAsked.end()); }
    for(size_t i=0;i<asked.size();++i) {
        Console* console=ConsoleIfKnown(asked[i]);
        // It stays asked for while it isn't in Aurora, while a game started
        // from the dashboard hasn't been seen ending, while the backup after
        // a game waits (it comes first: a look now would back the saves up
        // too, downloading them twice), while it shows the party wheel,
        // whose FTP server shows only offline profiles, and while a copy
        // writes to it (saves put there beside it would be unreadable).
        if(console && (!InAuroraNow(*console) || console->launchedAt!=0 || SavesQueued(console->address) || ShowsWheel(console->text) ||
                       CopyingTo(console->address))) continue;
        { std::lock_guard<std::mutex> hold(FollowLock); FollowAsked.erase(asked[i]); }
        if(!console) continue;
        FollowResult result=FollowConsole(*console);
        std::lock_guard<std::mutex> hold(FollowLock);
        // Another session has it now: asked for still, and the next one goes.
        if(result==FollowNotNow) { FollowAsked.insert(asked[i]); continue; }
        if(result==FollowUnread) FollowDone.erase(asked[i]);
        else FollowDone[asked[i]];  // Checked: not asked for again by the minute's look.
        return;
    }
}

// The dashboard ----------------------------------------------------------------

std::string WebAddress(const Options& o) { return o.webLan ? "0.0.0.0" : o.webAddress; }

// This computer's IPv4 addresses on networks with a gateway (Windows) or
// that are up (elsewhere): what netiso.xex.txt names.
std::vector<std::string> PcAddresses() {
    std::vector<std::string> out;
#ifdef _WIN32
    ULONG size=16384;
    std::vector<BYTE> buffer(size);
    IP_ADAPTER_ADDRESSES* list=(IP_ADAPTER_ADDRESSES*)buffer.data();
    ULONG flags=GAA_FLAG_INCLUDE_GATEWAYS|GAA_FLAG_SKIP_ANYCAST|GAA_FLAG_SKIP_MULTICAST|GAA_FLAG_SKIP_DNS_SERVER;
    if(GetAdaptersAddresses(AF_INET,flags,NULL,list,&size)==ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        list=(IP_ADAPTER_ADDRESSES*)buffer.data();
    }
    if(GetAdaptersAddresses(AF_INET,flags,NULL,list,&size)!=NO_ERROR) return out;
    for(IP_ADAPTER_ADDRESSES* a=list;a;a=a->Next) {
        if(a->OperStatus!=IfOperStatusUp || a->IfType==IF_TYPE_SOFTWARE_LOOPBACK || !a->FirstGatewayAddress) continue;
        for(IP_ADAPTER_UNICAST_ADDRESS* u=a->FirstUnicastAddress;u;u=u->Next) {
            char text[16]; AddressText(((sockaddr_in*)u->Address.lpSockaddr)->sin_addr.s_addr,text,sizeof(text));
            out.push_back(text);
        }
    }
#else
    struct ifaddrs* list;
    if(getifaddrs(&list)) return out;
    for(struct ifaddrs* a=list;a;a=a->ifa_next) {
        if(!a->ifa_addr || a->ifa_addr->sa_family!=AF_INET || !(a->ifa_flags&IFF_UP) || (a->ifa_flags&IFF_LOOPBACK)) continue;
        std::string name=a->ifa_name;
        if(!name.compare(0,6,"docker") || !name.compare(0,3,"br-") || !name.compare(0,4,"veth") || !name.compare(0,5,"virbr")) continue;
        char text[16]; AddressText(((sockaddr_in*)a->ifa_addr)->sin_addr.s_addr,text,sizeof(text));
        out.push_back(text);
    }
    freeifaddrs(list);
#endif
    return out;
}

// Updates ------------------------------------------------------------------

// What the update check found and how an install goes (UpdateLoop,
// InstallUpdate), for the dashboard.
struct UpdateStatus {
    bool checking, installing;
    long long checkedAt;     // When a check last got GitHub's answer (Unix time); 0: not yet.
    std::string error;       // Why the last check got none.
    bool found;              // latest is GitHub's newest release.
    update::Release latest;
    std::vector<update::Release> releases;  // All of them, newest first, for the changes since this version.
    std::string stage;       // While installing: download, check or restart.
    long long got, total;    // Of the download.
    std::string installError;
    std::string told;        // The version the log and the icon told about.
    UpdateStatus() : checking(false), installing(false), checkedAt(0), found(false), got(0), total(0) {}
};
UpdateStatus Updates;
std::mutex UpdateLock;
std::atomic<bool> CheckSoon(false);  // UpdateLoop checks within seconds.

// How this copy is updated: app (NetDisc360.exe installs it), docker (pull the
// image) or manual (download it, or build it, by hand).
const char* UpdateHow() {
#ifdef _WIN32
    if(InTray) return "app";
#endif
    return InDocker ? "docker" : "manual";
}

// Whether the server asks GitHub itself; if not, the page does.
bool ChecksUpdates(const Options& o) { return update::CanFetch() || !o.releasesFile.empty(); }

void UpdateJson(web::Json& j, const Options& o, bool notes) {
    std::vector<Installed> history;
    { std::lock_guard<std::mutex> hold(SettingsLock); history=UpdateHistory; }
    std::lock_guard<std::mutex> hold(UpdateLock);
    const UpdateStatus& u=Updates;
    bool newer=u.found && update::Compare(u.latest.version,NETDISC_VERSION)>0;
    j.Key("update").Open('{').Set("how",UpdateHow()).Set("checks",ChecksUpdates(o)).Set("checking",u.checking);
    j.Set("checkedAt",u.checkedAt).Set("error",u.error).Set("newer",newer);
    j.Set("installing",u.installing).Set("stage",u.stage).Set("got",u.got).Set("total",u.total).Set("installError",u.installError);
    if(u.found) {
        j.Key("latest").Open('{').Set("tag",u.latest.tag).Set("version",u.latest.version).Set("name",u.latest.name);
        j.Set("page",u.latest.page).Set("published",u.latest.published).Set("prerelease",u.latest.prerelease);
        j.Set("size",u.latest.exeSize).Set("exe",!u.latest.exeUrl.empty());
        if(notes) j.Set("notes",u.latest.notes);
        j.Close('}');
    } else j.Key("latest").Null();
    if(notes) {
        // Every release GitHub lists, newer: those since this version (the
        // changelog before an update), and this one's own notes.
        j.Key("releases").Open('[');
        for(size_t i=0;u.found && i<u.releases.size();++i) {
            const update::Release& r=u.releases[i];
            j.Open('{').Set("tag",r.tag).Set("version",r.version).Set("name",r.name).Set("notes",r.notes);
            j.Set("page",r.page).Set("published",r.published).Set("prerelease",r.prerelease).Set("newer",update::Compare(r.version,NETDISC_VERSION)>0).Close('}');
        }
        j.Close(']');
    }
    j.Key("history").Open('[');
    for(size_t i=history.size();i-->0;)
        j.Open('{').Set("version",history[i].version).Set("at",history[i].at).Set("how",history[i].how).Set("from",history[i].from).Set("backup",history[i].backup).Close('}');
    j.Close(']');
    j.Close('}');
}

// The LAN party's pictures and the consoles' title updates ------------------

// The party theme's pictures (its logo, its background photos), uploaded on
// the dashboard: in the folder "party" next to the settings file, under
// names the server gives them (logo.png, background3.jpg), never the
// browser's. Too big for the settings' backups, which leave them out.
enum { PartyPictureMost = 3 << 20, PartyBackgroundsMost = 8 };
std::mutex PartyFilesLock;  // While pictures are added or removed.

std::string PartyFolder(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"party"; }

std::string InFolder(const std::string& folder, const std::string& name) {
#ifdef _WIN32
    return folder+"\\"+name;
#else
    return folder+"/"+name;
#endif
}

// The pictures the party takes, by extension and type.
const char* const PictureTypes[][2]={ { "png", "image/png" }, { "jpg", "image/jpeg" }, { "webp", "image/webp" } };

// A picture's type by its file name's extension; NULL if it's no picture of ours.
const char* PictureType(const std::string& name) {
    size_t dot=name.rfind('.');
    for(size_t i=0;i<sizeof(PictureTypes)/sizeof(PictureTypes[0]) && dot!=std::string::npos;++i)
        if(name.compare(dot+1,std::string::npos,PictureTypes[i][0])==0) return PictureTypes[i][1];
    return NULL;
}

// The party's pictures as they are in its folder: the logo's file name ("" for
// none), and the background photos' in their order (by their number). version
// changes with any of them (their names, sizes and times; "" for none), so a
// page on another device (the big screen on a TV) loads them again.
struct PartyPictures { std::string logo; std::vector<std::string> backgrounds; long most; std::string version; PartyPictures() : most(0) {} };
PartyPictures PicturesNow(const Options& o) {
    PartyPictures out;
    std::string folder=PartyFolder(o);
    if(folder.empty()) return out;
    std::vector<config::Entry> files=config::Files(folder);
    std::vector<std::pair<long,std::string> > numbered;
    unsigned hash=2166136261u;  // FNV-1a over the pictures' names, sizes and times.
    for(size_t i=0;i<files.size();++i) {
        const std::string& name=files[i].name;
        if(!PictureType(name)) continue;
        std::string seen=name+"|"+Number(files[i].size)+"|"+Number(files[i].time)+";";
        for(size_t k=0;k<seen.size();++k) hash=(hash^(unsigned char)seen[k])*16777619u;
        std::string stem=name.substr(0,name.rfind('.'));
        if(stem=="logo") out.logo=name;
        else if(stem.size()>10 && stem.size()<=19 && !stem.compare(0,10,"background") && stem.find_first_not_of("0123456789",10)==std::string::npos)
            numbered.push_back(std::make_pair(atol(stem.c_str()+10),name));
    }
    std::sort(numbered.begin(),numbered.end());
    for(size_t i=0;i<numbered.size();++i) { out.backgrounds.push_back(numbered[i].second); out.most=std::max(out.most,numbered[i].first); }
    char version[12]; _snprintf_s(version,sizeof(version),_TRUNCATE,"%08x",hash);
    if(!out.logo.empty() || !out.backgrounds.empty()) out.version=version;
    return out;
}

void NamesJson(web::Json& j, const std::vector<std::string>& names) {
    j.Open('[');
    for(size_t i=0;i<names.size();++i) j.String(names[i]);
    j.Close(']');
}

void TeamsJson(web::Json& j, const std::vector<Team>& teams) {
    j.Open('[');
    for(size_t i=0;i<teams.size();++i) NamesJson(j,teams[i]);
    j.Close(']');
}

void PairsJson(web::Json& j, const std::vector<NamePair>& pairs) {
    j.Open('[');
    for(size_t i=0;i<pairs.size();++i) j.Open('[').String(pairs[i].first).String(pairs[i].second).Close(']');
    j.Close(']');
}

void SeatsJson(web::Json& j, const Seats& seats) {
    j.Open('{');
    for(size_t i=0;i<seats.size();++i) { j.Key(seats[i].first.c_str()); NamesJson(j,seats[i].second); }
    j.Close('}');
}

// The raffle wheel's latest spin (see Spin in party.h), with how far into it
// the server is now (elapsed, milliseconds; below 0 before the ask, never),
// so each screen turns its wheel from where the others are. null when there
// is none, or its draw was changed since.
void SpinJson(web::Json& j, const Spin& s) {
    if(!s.id || s.steps.empty()) { j.Null(); return; }
    j.Open('{').Set("id",(long long)s.id).Set("kind",s.kind).Set("title",s.title).Set("teams",s.teams).Key("wheel");
    NamesJson(j,s.wheel);
    j.Key("steps").Open('[');
    for(size_t i=0;i<s.steps.size();++i) {
        // Three decimals, as planned (Json's numbers keep six digits only).
        char to[32]; _snprintf_s(to,sizeof(to),_TRUNCATE,"%.3f",s.steps[i].to);
        j.Open('{').Set("segment",s.steps[i].segment).Set("team",s.steps[i].team).Key("to").Raw(to).Set("ms",s.steps[i].ms).Close('}');
    }
    j.Close(']').Set("leadMs",s.leadMs).Set("pauseMs",s.pauseMs).Set("totalMs",s.TotalMs()).Set("elapsed",(long long)((Now()-s.at)*1000)).Close('}');
}

// Readiness check per console (Marcus 2026-11-02): what stands between a
// party console and the next game, in plain sentences; none: ready.
std::vector<std::string> NotReady(const Party& p, const std::string& address) {
    std::vector<std::string> out;
    Console* c=ConsoleIfKnown(inet_addr(address.c_str()));
    bool on=false, disc=false;
    if(c) {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        on=!c->offline && (c->answers || c->connections>0);
        disc=c->connections>0;
    }
    if(!on) { out.push_back("It's off, or doesn't answer"); return out; }
    if(!disc) out.push_back("Its NetDisc360 disc drive isn't connected, so games from this PC can't start on it");
    if(ShowsWheel(address)) {
        std::lock_guard<std::mutex> hold(WheelSeenLock);
        std::map<std::string,unsigned>::const_iterator b=WheelBuild.find(address);
        if(WheelAppBuiltIn && NETDISC_BUILD_STAMP && b!=WheelBuild.end() && b->second<NETDISC_BUILD_STAMP) out.push_back("Its party app is older than this server's; it updates itself in Aurora");
    }
    // Every guest here has their profile on it (Marcus: on every party console).
    std::vector<GuestProfile> records=GuestProfilesNow();
    std::vector<std::string> here=GuestsHere(p), missing, none;
    for(size_t i=0;i<here.size();++i) {
        GuestProfile* r=GuestProfileNamed(records,here[i]);
        if(!r || r->xuid.empty()) none.push_back(here[i]);
        else if(std::find(r->on.begin(),r->on.end(),address)==r->on.end()) missing.push_back(here[i]);
    }
    auto names=[](const std::vector<std::string>& list) {
        std::string text;
        for(size_t i=0;i<list.size();++i) text+=(i ? (i+1==list.size() ? " and " : ", ") : "")+list[i];
        return text;
    };
    if(!missing.empty()) out.push_back(names(missing)+(missing.size()==1 ? "'s profile isn't" : "'s profiles aren't")+" on it yet");
    if(!none.empty()) out.push_back(names(none)+(none.size()==1 ? " has" : " have")+" no profile yet");
    // Its seated players signed in on its party screen.
    std::lock_guard<std::mutex> hold(PartyLock);
    std::vector<const PartySignInRecord*> in=SignedIn(p,address);
    int signedIn=0;
    for(size_t i=0;i<in.size();++i) if(in[i]) ++signedIn;
    if(p.drawn && !in.empty() && signedIn<int(in.size()))
        out.push_back(Number(signedIn)+" of "+Number(int(in.size()))+" seated players signed in");
    return out;
}

// The party as the page reads it (in /api/state).
bool Text(const web::Value& v, const char* key, std::string& out);
bool Strings(const web::Value& v, std::vector<std::string>& out);
void PartyJson(web::Json& j, const Party& p, const PartyPictures& pictures) {
    j.Open('{').Set("active",p.active).Set("name",p.name);
    j.Key("theme").Open('{').Set("preset",p.theme.preset).Set("accent",p.theme.accent).Set("accent2",p.theme.accent2);
    j.Set("person",p.theme.person).Set("age",p.theme.age).Set("logo",!pictures.logo.empty()).Set("backgrounds",int(pictures.backgrounds.size()));
    j.Set("pictures",pictures.version).Close('}');
    j.Set("gamemaster",p.gamemaster).Key("consoles");
    NamesJson(j,p.consoles);
    // Each guest, with what they did at the parties (GuestStats).
    std::vector<GuestStats> stats=GuestStatsNow();
    j.Key("guests").Open('[');
    for(size_t i=0;i<p.guests.size();++i) {
        j.Open('{').Set("name",p.guests[i].name).Set("here",p.guests[i].here);
        const GuestStats* g=NULL;
        for(size_t k=0;k<stats.size() && !g;++k) if(SameName(stats[k].name,p.guests[i].name)) g=&stats[k];
        if(g) {
            j.Key("stats").Open('{').Set("gamerscore",g->gamerscore).Set("achievements",g->achievements).Set("readAt",g->readAt)
             .Set("earned",p.active && g->partyStart>=0 && g->gamerscore>=g->partyStart ? g->gamerscore-g->partyStart : 0)
             .Set("playSeconds",g->playSeconds).Set("plays",g->plays).Set("lastGame",g->lastGame)
             .Set("parties",g->parties).Set("lastParty",g->lastParty).Close('}');
        }
        j.Close('}');
    }
    j.Close(']').Set("statsReading",StatsReading.load()).Set("teams",p.teams).Set("balance",BalanceNames[p.balance]).Set("game",p.game).Set("started",p.started).Set("idleOffMinutes",p.idleOffMinutes);
    j.Key("games");
    NamesJson(j,p.games);
    // The saved parties, each with what it holds in a few numbers.
    j.Key("presets").Open('[');
    std::vector<PartyPreset> presets=PartyPresetsNow();
    for(size_t i=0;i<presets.size();++i) {
        web::Value v;
        web::Parse(presets[i].setup,v);
        const web::Value* f;
        int guests=0, here=0;
        if((f=v.Get("guests")) && f->type==web::Value::Array)
            for(size_t k=0;k<f->items.size();++k) { ++guests; const web::Value* h=f->items[k].Get("here"); if(h && h->type==web::Value::Bool && h->boolean) ++here; }
        std::vector<std::string> consoles, games;
        if((f=v.Get("consoles"))) Strings(*f,consoles);
        if((f=v.Get("games"))) Strings(*f,games);
        std::string name;
        Text(v,"name",name);
        f=v.Get("teams");
        j.Open('{').Set("id",presets[i].id).Set("name",presets[i].name).Set("saved",presets[i].saved).Set("party",name).Set("guests",guests).Set("here",here)
         .Set("teams",f && f->type==web::Value::Number ? int(f->number) : 2).Key("consoles");
        NamesJson(j,consoles);
        j.Key("games");
        NamesJson(j,games);
        j.Close('}');
    }
    j.Close(']');
    // Join from a phone: the relay, the party code and its page, and how posting goes.
    {
        RelayState r;
        if(!p.phoneRelay.empty()) { std::lock_guard<std::mutex> hold(RelayLock); r=RelayNow; }
        j.Key("phone").Open('{').Set("relay",p.phoneRelay).Set("code",p.phoneRelay.empty() ? std::string() : p.phoneCode)
         .Set("url",p.phoneRelay.empty() || p.phoneCode.empty() ? std::string() : p.phoneRelay+"/"+p.phoneCode)
         .Set("ok",r.ok).Set("error",r.error).Set("joins",r.joins).Close('}');
    }
    j.Key("vote");
    VoteJson(j);
    // The live feed, newest first.
    j.Key("feed").Open('[');
    {
        std::lock_guard<std::mutex> hold(FeedLock);
        for(size_t i=Feed.size(),n=0;i-->0 && n<FeedShown;++n) j.Open('{').Set("at",Feed[i].at).Set("kind",Feed[i].kind).Set("text",Feed[i].text).Close('}');
    }
    j.Close(']');
    // Rounds won, and the points they give (most first).
    j.Key("wins").Open('[');
    for(size_t i=0;i<p.wins.size();++i) {
        j.Open('{').Set("round",p.wins[i].round).Set("game",p.wins[i].game).Set("team",p.wins[i].team).Set("at",p.wins[i].at).Key("players");
        NamesJson(j,p.wins[i].players);
        j.Close('}');
    }
    j.Close(']').Key("points").Open('[');
    std::vector<std::pair<std::string,int> > points=PartyPoints(p);
    for(size_t i=0;i<points.size();++i) j.Open('{').Set("name",points[i].first).Set("points",points[i].second).Close('}');
    j.Close(']').Key("teamColours").Open('[');
    for(size_t i=0;i<p.teamColours.size();++i) j.Int(p.teamColours[i]);
    j.Close(']').Key("palette").Open('[');
    for(int i=0;i<TeamColoursCount;++i)
        j.Open('{').Set("name",TeamPalette[i].name).Set("fill",TeamPalette[i].fill).Set("text",TeamPalette[i].text).Set("bright",TeamPalette[i].bright).Set("ink",TeamPalette[i].darkInk).Close('}');
    j.Close(']').Key("together");
    PairsJson(j,p.together);
    j.Key("apart");
    PairsJson(j,p.apart);
    j.Set("round",p.round).Key("drawn");
    if(p.drawn) {
        j.Open('{').Key("teams");
        TeamsJson(j,p.drawnTeams);
        j.Key("seats");
        SeatsJson(j,p.seats);
        j.Set("note",p.note).Set("kept",p.kept).Close('}');
    } else j.Null();
    j.Key("last");
    TeamsJson(j,p.last);
    j.Key("spin");
    SpinJson(j,p.spin);
    // Who signed in on each console's party screen: for each seat, the
    // controller (1-4) and gamertag, or null.
    j.Key("signedIn").Open('{');
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        for(size_t i=0;i<p.seats.size();++i) {
            std::vector<const PartySignInRecord*> seats=SignedIn(p,p.seats[i].first);
            j.Key(p.seats[i].first.c_str()).Open('[');
            for(size_t k=0;k<seats.size();++k)
                if(seats[k]) j.Open('{').Set("controller",seats[k]->controller+1).Set("gamertag",seats[k]->gamertag).Close('}');
                else j.Null();
            j.Close(']');
        }
    }
    j.Close('}').Key("ready").Open('{');
    for(size_t i=0;i<p.consoles.size();++i) {
        std::vector<std::string> problems=NotReady(p,p.consoles[i]);
        j.Key(p.consoles[i].c_str()).Open('[');
        for(size_t k=0;k<problems.size();++k) j.String(problems[k]);
        j.Close(']');
    }
    j.Close('}').Key("wheelOn").Open('[');
    {
        std::lock_guard<std::mutex> hold(WheelSeenLock);
        double now=Now();
        for(std::map<std::string,double>::const_iterator i=WheelSeen.begin();i!=WheelSeen.end();++i) if(now-i->second<WheelSeenSeconds) j.String(i->first);
    }
    j.Close(']');
    // The seated guests' profiles going to their consoles (PushSeatProfiles).
    j.Key("profilesTo").Open('{');
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        for(std::map<std::string,SeatProfiles>::const_iterator i=SeatPushes.begin();i!=SeatPushes.end();++i)
            j.Key(i->first.c_str()).Open('{').Set("state",i->second.state).Set("done",i->second.done).Set("total",i->second.total)
             .Set("now",i->second.now).Set("note",i->second.note).Close('}');
    }
    j.Close('}');
    j.Close('}');
}

// The title updates of the consoles compared (see LookTitleUpdates): those
// in only (the party's, in its order), or every console when it's empty.
// read: they were read once at least (readAt, time()); error: why the latest
// look failed.
struct ConsoleUpdates { std::string address; bool read; long long readAt; std::string error; std::vector<TitleUpdate> updates; };
std::vector<ConsoleUpdates> UpdatesOf(const std::vector<std::string>& only) {
    std::vector<Console*> consoles=AllConsoles();
    std::vector<ConsoleUpdates> out;
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t k=0;k<(only.empty() ? consoles.size() : only.size());++k)
        for(size_t i=0;i<consoles.size();++i) {
            const Console& c=*consoles[i];
            if(only.empty() ? i!=k : only[k]!=c.text) continue;
            if(only.empty() && c.Forgotten()) continue;
            ConsoleUpdates u;
            u.address=c.text; u.read=c.titleUpdatesRead!=0; u.readAt=c.titleUpdatesRead; u.error=c.titleUpdatesError; u.updates=c.titleUpdates;
            out.push_back(u);
        }
    return out;
}

// The consoles whose title updates are compared: the party's while it's on, else all (empty).
std::vector<std::string> ComparedConsoles() {
    Party p=CurrentParty();
    return p.active ? p.consoles : std::vector<std::string>();
}

// A title update as the page names it: "Title Update 8".
std::string UpdateName(const TitleUpdate& u) {
    if(u.version) return "Title Update "+Number(u.version);
    return u.name.empty() ? u.file : u.name;
}

// One game's title updates on consoles: the one each console that was read
// applies (NULL: none), the newest that any of them has (the highest
// version, then base version; of those for the game's own disc, its Media
// ID, when there are such), and whether the ones applied differ. The
// pointers are into consoles, which has to outlive the answer.
struct GameUpdates { std::vector<std::pair<std::string,const TitleUpdate*> > inUse; const TitleUpdate* newest; bool mismatch; };
GameUpdates JudgeUpdates(DWORD titleId, DWORD mediaId, const std::vector<ConsoleUpdates>& consoles) {
    GameUpdates g;
    g.newest=NULL; g.mismatch=false;
    if(!titleId) return g;
    bool ownDisc=false;
    for(size_t c=0;c<consoles.size() && mediaId;++c)
        for(size_t i=0;i<consoles[c].updates.size();++i) ownDisc=ownDisc || (consoles[c].updates[i].titleId==titleId && consoles[c].updates[i].mediaId==mediaId);
    std::vector<unsigned> versions;
    for(size_t c=0;c<consoles.size();++c) {
        if(!consoles[c].read) continue;
        const TitleUpdate* use=NULL;
        for(size_t i=0;i<consoles[c].updates.size();++i) {
            const TitleUpdate& u=consoles[c].updates[i];
            if(u.titleId!=titleId) continue;
            if((!ownDisc || u.mediaId==mediaId) && (!g.newest || u.version>g.newest->version || (u.version==g.newest->version && u.baseVersion>g.newest->baseVersion))) g.newest=&u;
            // Of those applied (one each disc), the one for this disc, else the highest.
            bool better=!use || ((u.mediaId==mediaId)!=(use->mediaId==mediaId) ? u.mediaId==mediaId : u.version>use->version);
            if(u.active && better) use=&u;
        }
        g.inUse.push_back(std::make_pair(consoles[c].address,use));
        unsigned version=use ? use->version : 0;
        if(std::find(versions.begin(),versions.end(),version)==versions.end()) versions.push_back(version);
    }
    g.mismatch=versions.size()>1;
    return g;
}

void CopiesJson(web::Json& j);
// The dashboard asks for its state every second; what it shows of the
// network and the game folders changes rarely, so those are looked up at most
// every few seconds (a NAS folder can take a while to answer).
std::mutex StateCacheLock;
std::vector<std::string> CachedAddresses;
double AddressesAt=-1;
std::map<std::string,std::pair<std::string,double> > CachedFolders;  // Folder: why it can't be opened ("" if it can), when looked.
std::vector<std::string> RecentPcAddresses() {
    {
        std::lock_guard<std::mutex> hold(StateCacheLock);
        if(AddressesAt>=0 && Now()-AddressesAt<10) return CachedAddresses;
    }
    std::vector<std::string> fresh=PcAddresses();
    std::lock_guard<std::mutex> hold(StateCacheLock);
    CachedAddresses=fresh; AddressesAt=Now();
    return fresh;
}
// Why a game folder can't be opened, looked at most every 5 seconds; "" if it can.
std::string RecentFolderProblem(const std::string& folder) {
    {
        std::lock_guard<std::mutex> hold(StateCacheLock);
        std::map<std::string,std::pair<std::string,double> >::iterator i=CachedFolders.find(folder);
        if(i!=CachedFolders.end() && Now()-i->second.second<5) return i->second.first;
    }
    std::string problem=nia::FolderProblem(folder);
    std::lock_guard<std::mutex> hold(StateCacheLock);
    if(CachedFolders.size()>64) CachedFolders.clear();
    CachedFolders[folder]=std::make_pair(problem,Now());
    return problem;
}

void HealthJson(web::Json& j);

// The consoles' choices of how they get the games (see TileChoice), with
// each game by the name the dashboard shows it by.
std::map<std::string,TileChoice> TileChoicesShown() {
    std::map<std::string,TileChoice> choices;
    { std::lock_guard<std::mutex> hold(SettingsLock); choices=TileChoices; }
    std::map<std::string,std::string> names;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size();++i) names[Lower(GamesList[i].name)]=config::ToUtf8(WithoutIso(GamesList[i].name));
    }
    for(std::map<std::string,TileChoice>::iterator c=choices.begin();c!=choices.end();++c) {
        std::map<std::string,std::string> shown;
        for(std::map<std::string,std::string>::const_iterator g=c->second.games.begin();g!=c->second.games.end();++g) {
            std::map<std::string,std::string>::const_iterator name=names.find(g->first);
            shown[name!=names.end() ? name->second : config::ToUtf8(WithoutIso(g->first))]=g->second;
        }
        c->second.games.swap(shown);
    }
    return choices;
}
// "tiles": {"mode": "" (the default), folder, god or none, "games": {name: mode}}.
void TileChoiceJson(web::Json& j, const std::map<std::string,TileChoice>& choices, const std::string& address) {
    std::map<std::string,TileChoice>::const_iterator c=choices.find(address);
    j.Key("tiles").Open('{').Set("mode",c==choices.end() ? std::string() : c->second.mode).Key("games").Open('{');
    if(c!=choices.end()) for(std::map<std::string,std::string>::const_iterator g=c->second.games.begin();g!=c->second.games.end();++g) j.Set(g->first.c_str(),g->second);
    j.Close('}').Close('}');
}

bool Text(const web::Value& v, const char* key, std::string& out);
bool Save();

// POST /api/consoles/tiles {address, mode, games: {name: mode}}: how that
// console gets the games; mode "" goes by the default, and games, if sent,
// is every game that goes otherwise than mode.
bool SetTileChoice(const web::Value& v, std::string& error) {
    std::string address, mode;
    if(!Text(v,"address",address) || inet_addr(address.c_str())==INADDR_NONE) { error="Send the console's address."; return false; }
    bool modeSent=Text(v,"mode",mode);
    if(modeSent && !mode.empty() && !IsTileMode(mode)) { error="A console gets its games as folder, god or none."; return false; }
    const web::Value* games=v.Get("games");
    std::map<std::string,std::string> picks;
    if(games) {
        if(games->type!=web::Value::Object) { error="games is {name: mode}."; return false; }
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<games->fields.size();++i) {
            const std::string& name=games->fields[i].first;
            const web::Value& m=games->fields[i].second;
            if(m.type!=web::Value::String || (!m.text.empty() && !IsTileMode(m.text))) { error="A game goes as folder, god or none."; return false; }
            if(m.text.empty()) continue;
            const IsoFile* game=NULL;
            for(size_t k=0;k<GamesList.size() && !game;++k) if(config::ToUtf8(WithoutIso(GamesList[k].name))==name) game=&GamesList[k];
            if(!game) { error="There's no game called "+name+" here."; return false; }
            picks[Lower(game->name)]=m.text;
        }
    }
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        TileChoice& c=TileChoices[address];
        if(modeSent) c.mode=mode;
        if(games) c.games.swap(picks);
        if(c.mode.empty() && c.games.empty()) TileChoices.erase(address);
    }
    Save();
    Log("Xbox %s: its games come %s now (set on the dashboard).",address.c_str(),
        mode==TileGod ? "as Games on Demand" : mode==TileNone ? "not at all" : mode==TileFolder ? "as game folders" : "as the default says");
    ++PushGeneration;
    return true;
}

void State(web::Reply& out) {
    Options o;
    std::vector<KnownConsole> known;
    { std::lock_guard<std::mutex> hold(SettingsLock); o=Settings; known=Known; }
    web::Json j;
    j.Open('{').Set("name","NetDisc360").Set("version",NETDISC_VERSION).Set("commit",NETDISC_COMMIT).Set("built",__DATE__ " " __TIME__);
#ifdef _WIN32
    j.Set("platform","windows");
#else
    j.Set("platform","linux");
#endif
    j.Set("tray",InTray).Set("time",(long long)time(NULL)).Set("uptime",Now()-StartedAt);
    j.Key("ports").Open('{').Set("netiso",o.port).Set("web",o.webPort).Close('}');
    j.Key("addresses").Open('[');
    std::vector<std::string> addresses=RecentPcAddresses();
    for(size_t i=0;i<addresses.size();++i) j.String(addresses[i]);
    j.Close(']');

    SyncJson(j,o);
    ConflictsJson(j);
    j.Key("settings").Open('{');
    j.Key("xboxes").Open('[');
    for(size_t i=0;i<o.xboxes.size();++i) { char text[16]; AddressText(o.xboxes[i],text,sizeof(text)); j.String(text); }
    j.Close(']');
    j.Set("ftpUser",o.ftpUser).Set("ftpPasswordSet",!o.ftpPassword.empty());  // Never the password itself.
    j.Set("push",o.push).Set("canPush",CanPush).Set("category",o.filter).Set("scan",o.scan);
    j.Set("xboxFolder",o.xboxFolder).Set("aurora",o.aurora).Set("setupDone",o.setupDone).Set("wizardDone",o.wizardDone);
    j.Key("preset").Open('{').Set("folders",Given.folders).Set("xboxes",Given.xboxes).Set("ftp",Given.ftp).Close('}');
    j.Set("saved",!o.configPath.empty()).Set("webLan",o.webLan).Set("webAddress",WebAddress(o)).Set("lanSwitch",o.webAddress=="127.0.0.1");
    j.Set("password",!web::PasswordHash().empty()).Set("passwordFixed",PasswordFixed);
    j.Set("backupEvery",o.backupEvery).Set("backupKeep",o.backupKeep);
    j.Set("updateCheck",o.updateCheck).Set("updateAuto",o.updateAuto).Set("updatePrerelease",o.updatePrerelease);
    j.Set("wake",o.wake).Set("wakeMac",o.wakeMac).Set("saveBackup",o.saveBackup).Set("saveKeep",o.saveKeep).Set("saveFollow",o.saveFollow).Set("tuAuto",o.tuAuto);
    j.Set("tuFolder",o.tuFolder).Set("tuFolderSuggested",TuFolderSuggestion(o)).Set("tuAutoHour",o.tuAutoHour).Set("tuAhead",o.tuAhead).Set("tuPush",o.tuPush);
    {
        std::string mac,address;
        WakeAdapter(o,mac,address);
        j.Key("wakeAdapter").Open('{').Set("mac",mac).Set("address",address).Close('}');
    }
    j.Set("skipInstalled",o.skipInstalled).Set("installedFolders",o.installedFolders).Set("auroraScripts",o.auroraScripts).Set("tileMode",o.tileMode);
    j.Set("restartAurora",o.restartAurora).Set("auroraWebUser",o.auroraWebUser).Set("auroraWebPasswordSet",!o.auroraWebPassword.empty());
    j.Set("auroraWebPort",o.auroraWebPort).Set("followAddress",o.followAddress).Set("keepAwake",o.keepAwake).Set("autoOffMinutes",o.autoOffMinutes);
    j.Set("showName",o.showName).Set("tidyAurora",o.tidyAurora).Set("pluginSet",o.pluginSet).Set("pluginKit",o.pluginKit);
    j.Set("statsShare",o.statsShare).Set("statsOn",!o.statsUrl.empty());
#ifdef _WIN32
    if(InTray) j.Set("startWithWindows",StartsWithWindows());
#endif
    j.Close('}');
    j.Key("files").Open('{').Set("settings",o.configPath).Set("discMap",DiscMapPath(o.configPath));
    j.Set("backups",o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"Backups").Close('}');
    UpdateJson(j,o,false);

    std::vector<IsoFile> games;
    long long version;
    bool scanned;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList; version=GamesVersion; scanned=GamesScanned; }
    int duplicates=0,conflicts=0;
    {
        std::lock_guard<std::mutex> hold(DuplicatesLock);
        for(size_t i=0;i<Conflicts.size();++i) { duplicates+=int(Conflicts[i].copies.size())-1; conflicts+=Conflicts[i].open; }
    }
    { std::lock_guard<std::mutex> hold(GamesListLock); version=GamesVersion; }
    j.Key("library").Open('{').Set("games",int(games.size())).Set("duplicates",duplicates).Set("conflicts",conflicts);
    j.Set("version",version).Set("scanned",scanned).Close('}');
    j.Key("folders").Open('[');
    for(size_t i=0;i<o.folders.size();++i) {
        int count=0;
        for(size_t g=0;g<games.size();++g) if(Within(games[g].path,o.folders[i])) ++count;
        bool emptied;
        { std::lock_guard<std::mutex> hold(MissingLock); emptied=EmptiedFolders.count(o.folders[i])!=0; }
        std::string problem=RecentFolderProblem(o.folders[i]);
        j.Open('{').Set("path",config::ToUtf8(o.folders[i])).Set("games",count).Set("found",problem.empty()).Set("emptied",emptied);
        if(!problem.empty()) j.Set("problem",config::ToUtf8(problem));
        j.Close('}');
    }
    j.Close(']');

    std::vector<Console*> consoles=AllConsoles();
    U64 total=0;
    double rate=0;
    std::map<std::string,TileChoice> tileChoices=TileChoicesShown();
    j.Key("consoles").Open('[');
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        long long last=RateSecond;
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            total+=c.sent;
            rate+=c.RateAt(last);
            if(c.Forgotten()) continue;
            long long at=c.seenAt;
            // Its own name, or as last read (the settings file's).
            std::string name=c.name, id=c.identity.udn;
            for(size_t k=0;k<known.size() && name.empty();++k) if(known[k].address==c.text) name=known[k].name;
            j.Open('{').Set("address",c.text).Set("name",name).Set("id",id).Set("connections",c.connections.load()).Set("sent",(unsigned long long)c.sent.load());
            j.Set("ftp",c.ftp.load()).Set("synced",c.synced.load()).Set("mounted",config::ToUtf8(WithoutIso(c.mounted))).Set("push",c.push.load());
            if(c.pushTotal) j.Key("pushing").Open('{').Set("done",c.pushDone.load()).Set("total",c.pushTotal.load()).Close('}');
            j.Set("playing",c.connections>0 && !c.mounted.empty() && !c.inAurora).Set("inAurora",c.inAurora.load());
            bool answers=c.answers && !c.offline;  // Before pingMs: PingLoop sets pingMs first, so answers implies a ping time.
            j.Set("ping",c.pingMs.load()).Set("answers",answers).Set("offline",c.offline.load());
            long long answered=c.answeredAt;
            j.Set("answered",answered<0 ? 0LL : (long long)time(NULL)-(long long)(Now()-answered/1000.0));
            j.Set("seen",at<0 ? 0LL : (long long)time(NULL)-(long long)(Now()-at/1000.0));
            j.Key("rate").Open('[');
            for(long long s=last-RateSeconds+1;s<=last;++s) j.Number(c.RateAt(s));
            j.Close(']').Key("events").Open('[');
            for(size_t e=0;e<c.recent.size();++e)
                j.Open('{').Set("time",c.recent[e].time).Set("kind",EventKinds[c.recent[e].kind]).Set("text",config::ToUtf8(c.recent[e].text)).Close('}');
            j.Close(']');
            TileChoiceJson(j,tileChoices,c.text);
            j.Set("godTiles",(long long)c.godTiles.size()).Close('}');
        }
    }
    for(size_t k=0;k<known.size();++k) {
        bool listed=false;
        for(size_t i=0;i<consoles.size() && !listed;++i) listed=known[k].address==consoles[i]->text;
        if(listed) continue;
        j.Open('{').Set("address",known[k].address).Set("name",known[k].name).Set("id",known[k].identity.udn).Set("connections",0).Set("sent",0).Set("ftp",0).Set("synced",0LL).Set("mounted","");
        j.Set("playing",false).Set("inAurora",false).Set("ping",-1).Set("answers",false).Set("offline",false).Set("answered",0LL);
        j.Set("push",o.xboxes.empty() || std::find(o.xboxes.begin(),o.xboxes.end(),inet_addr(known[k].address.c_str()))!=o.xboxes.end());
        j.Set("seen",known[k].seen).Key("rate").Open('[').Close(']').Key("events").Open('[').Close(']');
        TileChoiceJson(j,tileChoices,known[k].address);
        j.Set("godTiles",0LL).Close('}');
    }
    j.Close(']');
    // Each profile's latest game on each console (Last played), with whose
    // it is when it's a user's, and whether its gamer picture is the one
    // NetDisc360 gave it.
    {
        std::vector<LastPlay> last;
        { std::lock_guard<std::mutex> hold(LastPlaysLock); last=LastPlays; }
        std::map<std::string,std::pair<std::string,bool> > whose;  // By XUID: the user's name, and NetDisc360 made it.
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            for(size_t i=0;i<Users.size();++i) if(!Users[i].removed && !Users[i].xuid.empty()) whose[Users[i].xuid]=std::make_pair(Users[i].name,!Users[i].adopted);
        }
        j.Key("lastPlayed").Open('[');
        for(size_t i=0;i<last.size();++i) {
            const LastPlay& p=last[i];
            char title[12]; _snprintf_s(title,sizeof(title),_TRUNCATE,"%08X",p.titleId);
            std::map<std::string,std::pair<std::string,bool> >::const_iterator u=whose.find(p.xuid);
            j.Open('{').Set("address",p.address).Set("xuid",p.xuid).Set("gamertag",p.gamertag).Set("game",p.game).Set("titleId",p.titleId ? std::string(title) : std::string());
            j.Set("at",p.at).Set("seconds",p.seconds).Set("user",u!=whose.end() ? u->second.first : std::string()).Set("picture",u!=whose.end() && u->second.second).Close('}');
        }
        j.Close(']');
    }
    double peak;
    { std::lock_guard<std::mutex> hold(ConsoleLock); peak=Peak; }
    j.Key("totals").Open('{').Set("sent",(unsigned long long)total).Set("rate",rate).Set("peak",peak).Close('}');

    Party party=CurrentParty();
    j.Key("party");
    PartyJson(j,party,PicturesNow(o));
    // Games whose consoles (the party's while it's on) apply different title updates.
    std::vector<ConsoleUpdates> updates=UpdatesOf(party.active ? party.consoles : std::vector<std::string>());
    std::set<DWORD> mismatched;
    for(size_t i=0;i<games.size();++i) if(!mismatched.count(games[i].titleId) && JudgeUpdates(games[i].titleId,games[i].mediaId,updates).mismatch) mismatched.insert(games[i].titleId);
    // One titleUpdates for both: TuVersion for the TU badges, mismatches for the party.
    j.Key("titleUpdates").Open('{').Set("version",TuVersion.load()).Set("mismatches",int(mismatched.size())).Set("ready",!Current().tuFolder.empty()).Close('}');

    j.Key("events").Open('[');
    {
        std::lock_guard<std::mutex> hold(EventLock);
        for(size_t i=Events.size()>50 ? Events.size()-50 : 0;i<Events.size();++i) {
            const Happening& h=Events[i];
            j.Open('{').Set("id",h.id).Set("time",h.time).Set("kind",EventKinds[h.kind]).Set("text",config::ToUtf8(h.text)).Close('}');
        }
    }
    j.Close(']');
    HealthJson(j);
    CopiesJson(j);
    { std::lock_guard<std::mutex> hold(LogLock); j.Set("logId",LogCount); }
    { int running; long long failed; tasks::Counts(running,failed); j.Key("tasks").Open('{').Set("running",running).Set("lastFailed",failed).Close('}'); }
    j.Close('}');
    out.body=j.Text();
}

const char* KindName(DiscKind kind) { return kind==DiscIso ? "iso" : kind==DiscCso ? "cso" : kind==DiscGod ? "god" : "folder"; }

void GameJson(web::Json& j, const IsoFile& g, const std::vector<std::string>& folders) {
    char title[12]; _snprintf_s(title,sizeof(title),_TRUNCATE,"%08X",g.titleId);
    int folder=-1;
    for(size_t f=0;f<folders.size() && folder<0;++f) if(Within(g.path,folders[f])) folder=int(f);
    U64 size=g.size;
    bool known=g.kind!=DiscFolder;
    if(!known) {
        std::map<std::string,std::pair<long long,U64> >::const_iterator s=FolderSizes.find(g.path);
        if(s!=FolderSizes.end()) { size=s->second.second; known=true; }
    }
    j.Set("name",config::ToUtf8(WithoutIso(g.name))).Set("path",config::ToUtf8(g.path)).Set("kind",KindName(g.kind));
    j.Set("size",(unsigned long long)size).Set("sizeKnown",known).Set("titleId",g.titleId ? std::string(title) : std::string());
    if(g.imageSize) j.Set("imageSize",(unsigned long long)g.imageSize);  // A CSO's disc, uncompressed.
    if(!g.csoCopy.empty()) j.Set("csoCopy",config::ToUtf8(g.csoCopy)).Set("csoSize",(unsigned long long)g.csoSize);
    j.Set("disc",g.disc).Set("mediaId",g.mediaId ? Hex8(g.mediaId) : std::string()).Set("folder",folder).Set("installDisc",config::ToUtf8(WithoutIso(g.installDisc)));
    j.Set("role",g.role).Set("roleLabel",g.roleLabel).Set("incomplete",g.incomplete);
    // System Link (see systemlink.h): players on one console and in all, null where it isn't known.
    const SystemLinkGame* link=g.titleId ? FindSystemLink(g.titleId) : NULL;
    j.Set("systemLink",link!=NULL).Key("perConsole");
    if(link && link->perConsole) j.Int(link->perConsole); else j.Null();
    j.Key("total");
    if(link && link->total) j.Int(link->total); else j.Null();
    U64 content=0;
    for(size_t i=0;i<g.packages.size();++i) content+=g.packages[i].size;
    j.Set("packages",int(g.packages.size())).Set("contentSize",(unsigned long long)content);
    j.Set("xbe",g.xbe).Set("xefu",g.xefu).Set("xefuWhy",g.xefuWhy);
}

void Games(web::Reply& out) {
    std::vector<std::string> folders=Current().folders;
    // The consoles with a tile for each game (by its listed name, in lower
    // case), and with it installed (by Title ID and disc), from their latest push.
    std::map<std::string,std::vector<std::string> > tiles;
    std::map<std::pair<DWORD,int>,std::vector<std::string> > installed;
    std::vector<Console*> consoles=AllConsoles();
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<consoles.size();++i) {
            const Console& c=*consoles[i];
            for(std::map<std::string,std::string>::const_iterator t=c.tiles.begin();t!=c.tiles.end();++t) tiles[t->first].push_back(c.text);
            for(std::map<std::string,std::string>::const_iterator t=c.godTiles.begin();t!=c.godTiles.end();++t) tiles[t->first].push_back(c.text);
            for(size_t k=0;k<c.installed.size();++k) {
                std::vector<std::string>& on=installed[std::make_pair(c.installed[k].titleId,c.installed[k].disc)];
                if(std::find(on.begin(),on.end(),std::string(c.text))==on.end()) on.push_back(c.text);
            }
        }
    }
    // The title updates of the consoles compared (the party's while it's on).
    std::vector<ConsoleUpdates> updates=UpdatesOf(ComparedConsoles());
    // The play history, with the games being played now counted so far.
    std::map<std::string,Played> plays;
    {
        std::lock_guard<std::mutex> hold(PlaysLock);
        plays=Plays;
        for(std::map<std::string,Played>::const_iterator p=OtherPlays.begin();p!=OtherPlays.end();++p) {
            Played& mine=plays[p->first];
            mine.times+=p->second.times; mine.seconds+=p->second.seconds; mine.last=std::max(mine.last,p->second.last);
        }
    }
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<consoles.size();++i)
            if(!consoles[i]->game.empty()) plays[Lower(consoles[i]->game)].seconds+=std::max(0.0,Now()-consoles[i]->gameSince);
    }
    web::Json j;
    j.Open('{');
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        j.Set("version",GamesVersion).Key("games").Open('[');
        for(size_t i=0;i<GamesList.size();++i) {
            const IsoFile& g=GamesList[i];
            j.Open('{');
            GameJson(j,g,folders);
            std::map<std::string,std::vector<std::string> >::const_iterator t=tiles.find(Lower(g.name));
            j.Key("tiles").Open('[');
            for(size_t k=0;t!=tiles.end() && k<t->second.size();++k) j.String(t->second[k]);
            j.Close(']');
            std::map<std::string,Played>::const_iterator p=plays.find(Lower(config::ToUtf8(WithoutIso(g.name))));
            if(p!=plays.end()) j.Set("plays",p->second.times).Set("played",p->second.seconds).Set("lastPlayed",p->second.last);
            std::map<std::pair<DWORD,int>,std::vector<std::string> >::const_iterator n=g.titleId ? installed.find(std::make_pair(g.titleId,g.disc)) : installed.end();
            j.Key("installedOn").Open('[');
            for(size_t k=0;n!=installed.end() && k<n->second.size();++k) j.String(n->second[k]);
            j.Close(']');
            // The title update each console applies to it (null: none), and whether they differ.
            GameUpdates u=JudgeUpdates(g.titleId,g.mediaId,updates);
            j.Key("titleUpdates").Open('{');
            for(size_t k=0;k<u.inUse.size();++k) {
                j.Key(u.inUse[k].first.c_str());
                if(u.inUse[k].second) j.String(UpdateName(*u.inUse[k].second)); else j.Null();
            }
            j.Close('}').Set("tuMismatch",u.mismatch).Close('}');
        }
        j.Close(']');
    }
    // Each game that is there more than once, with every copy, the served one first.
    j.Key("conflicts").Open('[');
    {
        std::lock_guard<std::mutex> hold(DuplicatesLock);
        std::lock_guard<std::mutex> sizes(GamesListLock);
        for(size_t i=0;i<Conflicts.size();++i) {
            const Conflict& c=Conflicts[i];
            j.Open('{').Set("key",c.key).Set("name",config::ToUtf8(c.name)).Set("served",config::ToUtf8(c.served.path));
            j.Set("chosen",c.chosen).Set("open",c.open).Key("copies").Open('[');
            for(size_t k=0;k<c.copies.size();++k) { j.Open('{'); GameJson(j,c.copies[k],folders); j.Close('}'); }
            j.Close(']').Close('}');
        }
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// Compressing games -------------------------------------------------------------
//
// One at a time, in the order asked on the dashboard: an ISO in the game
// folders, or one in a .7z or .zip archive there, into a CSO file next to it
// (compress.h). The new file is found by the next look at the folders.

struct CompressJob { std::string source, output; int entry; std::string name; U64 image=0; };  // image: its disc's bytes.
struct CompressDone { std::string name, source, output, error; bool ok; CompressResult result; double seconds; long long time; };
std::mutex CompressLock;
std::condition_variable CompressWake;
std::deque<CompressJob> CompressQueue;
CompressJob CompressNow;
bool Compressing=false;
double CompressStarted=0;
CompressProgress CompressAt;
std::atomic<bool> CompressStop(false);
std::vector<CompressDone> CompressRecent;  // The newest last.
std::once_flag CompressStarter;
// The archives in the game folders, looked for at most every ArchiveSeconds.
const double ArchiveSeconds=15;
std::vector<ArchiveFile> ArchivesFound;
double ArchivesAt=-1e9;

std::string GB(U64 bytes) { char text[32]; _snprintf_s(text,sizeof(text),_TRUNCATE,"%.1f GB",double(bytes)/1e9); return text; }

void CompressLoop() {
    for(;;) {
        CompressJob job;
        {
            std::unique_lock<std::mutex> hold(CompressLock);
            CompressWake.wait(hold,[] { return !CompressQueue.empty(); });
            job=CompressQueue.front(); CompressQueue.pop_front();
            CompressNow=job; Compressing=true; CompressStarted=Now(); CompressStop=false;
        }
        Log("Compressing %s into %s.",job.name.c_str(),job.output.c_str());
        Event(EventInfo,"Compressing %s",job.name.c_str());
        CompressDone done;
        done.name=job.name; done.source=job.source; done.output=job.output;
        tasks::Run task("compress","Compress "+job.name,job.output.substr(0,job.output.find_last_of("/\\")));
        task.Follow([](std::string& detail, double& at, double& total) {
            static const char* const Steps[]={ "Reading its file table", "Compressing", "Checking the new file" };
            detail=Steps[std::min(2,std::max(0,CompressAt.step.load()))]; at=double(CompressAt.done.load()); total=double(CompressAt.total.load());
        });
        done.ok=CompressDisc(job.source,job.entry,job.output,false,CompressAt,&CompressStop,done.result,done.error);
        if(!done.ok) { if(CompressStop) task.Stop(); else task.Fail(done.error); }
        done.seconds=Now()-CompressStarted; done.time=(long long)time(NULL);
        if(done.ok) {
            const CompressResult& r=done.result;
            Log("%s: compressed in %.0f s, %s of %s%s.",job.name.c_str(),done.seconds,GB(r.outputBytes).c_str(),GB(r.imageBytes).c_str(),
                r.whole ? " (its file table couldn't be read, so all of the disc was kept)" : "");
            Event(EventGood,"%s compressed to %s",job.name.c_str(),GB(r.outputBytes).c_str());
        } else {
            Log("%s: not compressed: %s.",job.name.c_str(),done.error.c_str());
            Event(EventWarning,"%s wasn't compressed: %s",job.name.c_str(),done.error.c_str());
        }
        ScanSoon=true;
        std::lock_guard<std::mutex> hold(CompressLock);
        Compressing=false;
        ArchivesAt=-1e9;
        CompressRecent.push_back(done);
        if(CompressRecent.size()>20) CompressRecent.erase(CompressRecent.begin());
    }
}

// The most room the ones being made and waiting may still take (all on one
// drive, to be safe): what each may need, less what the one being made has
// already written... which isn't known, so all of it.
U64 CompressReserved() {
    U64 reserved=Compressing ? RoomToCompress(CompressNow.image) : 0;
    for(size_t i=0;i<CompressQueue.size();++i) reserved+=RoomToCompress(CompressQueue[i].image);
    return reserved;
}

// Whether output's own ISO is next to it, so that ISO plays instead (see Scan).
bool IsoNextTo(const std::string& output) {
    std::string iso=output.substr(0,output.size()-4)+".iso";
    FILE* f=fopen(iso.c_str(),"rb");
    if(f) fclose(f);
    return f!=NULL;
}

// Whether output is being made or waits to be.
bool CompressPlanned(const std::string& output) {
    if(Compressing && CompressNow.output==output) return true;
    for(size_t i=0;i<CompressQueue.size();++i) if(CompressQueue[i].output==output) return true;
    return false;
}

// body's path, if it is a file in the game folders (native); else empty.
std::string GameFolderFile(const web::Value& body) {
    const web::Value* p=body.Get("path");
    std::string path=p && p->type==web::Value::String ? config::FromUtf8(p->text) : std::string();
    std::vector<std::string> folders=Current().folders;
    bool inside=false;
    for(size_t i=0;i<folders.size() && !inside;++i) inside=Within(path,CleanFolder(folders[i]));
    bool up=path.find("/../")!=std::string::npos || path.find("\\..\\")!=std::string::npos || path.find("\\../")!=std::string::npos || path.find("/..\\")!=std::string::npos;
    return path.empty() || !inside || up || path.find('\0')!=std::string::npos ||
           path.find_first_of("*?")!=std::string::npos ? std::string() : path;
}

bool StartCompress(const web::Value& body, std::string& error) {
    const web::Value* e=body.Get("entry");
    std::string path=GameFolderFile(body);
    int entry=e && e->type==web::Value::Number ? int(e->number) : -1;
    if(path.empty()) { error="That file isn't in your game folders."; return false; }
    CompressJob job; job.source=path; job.entry=-1;
    std::string leaf=path.substr(path.find_last_of("/\\")+1);
    if(path.size()>4 && !_stricmp(path.c_str()+path.size()-4,".iso")) {
        job.output=CsoPathFor(path); job.name=WithoutIso(leaf); job.image=FileBytes(path);
    } else if(IsArchiveName(path)) {
        std::vector<ArchiveDisc> discs;
        if(!ListArchive(path,discs,error)) { error="Can't read "+leaf+": "+error+"."; return false; }
        if(entry<0 && discs.size()==1) entry=0;
        if(entry<0 || size_t(entry)>=discs.size()) { error="That disc isn't in "+leaf+"."; return false; }
        job.entry=entry; job.output=CsoPathFor(path,discs,size_t(entry));
        job.name=WithoutIso(config::FromUtf8(discs[entry].name)); job.image=discs[entry].size;
    } else { error="Only ISOs and .7z or .zip archives can be compressed."; return false; }
    FILE* there=fopen(job.output.c_str(),"rb");
    if(there) { fclose(there); error=job.output+" is there already."; return false; }
    std::call_once(CompressStarter,[] { std::thread(CompressLoop).detach(); });
    std::lock_guard<std::mutex> hold(CompressLock);
    if(CompressPlanned(job.output)) { error=job.name+" is being compressed already."; return false; }
    // Checked before it starts, with the room the ones before it may take.
    std::string why;
    if(!RoomFor(job.output,job.image,CompressReserved(),why)) { error="There isn't room on the drive for "+job.name+": "+why+"."; return false; }
    CompressQueue.push_back(job);
    CompressWake.notify_one();
    return true;
}

// Deletes (to the Recycle Bin on Windows) an ISO or archive in the game
// folders once every disc in it has a compressed copy next to it that holds
// that disc whole: the copy then plays in its place, with the same tile.
bool RemoveOriginal(const web::Value& body, std::string& said, std::string& error) {
    std::string path=GameFolderFile(body);
    if(path.empty()) { error="That file isn't in your game folders."; return false; }
    std::string leaf=path.substr(path.find_last_of("/\\")+1);
    std::vector<std::string> outputs;
    const std::string original=config::ToUtf8(path);
    long long size, modified;
    if(!config::Stamp(original,size,modified)) { error=leaf+" can't be read."; return false; }
    bool iso=path.size()>4 && !_stricmp(path.c_str()+path.size()-4,".iso");
    if(iso) outputs.push_back(CsoPathFor(path));
    else if(IsArchiveName(path)) {
        std::vector<ArchiveDisc> discs;
        bool other=false;
        if(!ListArchive(path,discs,error,&other)) { error="Can't read "+leaf+": "+error+"."; return false; }
        if(discs.empty()) { error=leaf+" contains no discs, so it stays."; return false; }
        if(other) { error=leaf+" also contains files outside the discs, so it stays."; return false; }
        for(size_t i=0;i<discs.size();++i) outputs.push_back(CsoPathFor(path,discs,i));
    } else { error="Only an ISO or archive with a compressed copy can be deleted here."; return false; }
    {
        std::lock_guard<std::mutex> hold(CompressLock);
        for(size_t i=0;i<outputs.size();++i)
            if(CompressPlanned(outputs[i]) || (Compressing && CompressNow.source==path)) { error=leaf+" is being compressed: wait until it's done."; return false; }
    }
    for(size_t i=0;i<outputs.size();++i) {
        std::string why, name=outputs[i].substr(outputs[i].find_last_of("/\\")+1);
        FILE* there=fopen(outputs[i].c_str(),"rb");
        if(there) fclose(there);
        else { error=leaf+" isn't compressed yet ("+name+" isn't there), so it stays."; return false; }
        if(!CsoHolds(outputs[i],path,iso ? -1 : int(i),why)) { error=leaf+" stays: "+why+"."; return false; }
    }
    std::string why;
    long long nowSize, nowModified;
    if(!config::Stamp(original,nowSize,nowModified) || size!=nowSize || modified!=nowModified) {
        error=leaf+" changed during verification, so it stays."; return false;
    }
    if(!config::Recycle(original,why)) { error=leaf+" stays: "+why+"."; return false; }
#ifdef _WIN32
    said=leaf+" was removed; its compressed copy plays now.";
#else
    said=leaf+" is deleted; its compressed copy plays now.";
#endif
    Log("Deleted %s: its compressed copy (%s) holds the same disc.",path.c_str(),outputs[0].c_str());
    Event(EventGood,"%s deleted; its compressed copy plays now",leaf.c_str());
    ScanSoon=true;
    { std::lock_guard<std::mutex> hold(CompressLock); ArchivesAt=-1e9; }
    return true;
}

// Stops the one being made or takes it off the queue: output, the .cso it
// makes (one disc of an archive), or path, its source (each disc from it).
void StopCompress(const web::Value& body) {
    const web::Value* p=body.Get("path");
    const web::Value* o=body.Get("output");
    std::string path=p && p->type==web::Value::String ? config::FromUtf8(p->text) : std::string();
    std::string output=o && o->type==web::Value::String ? config::FromUtf8(o->text) : std::string();
    auto stops=[&](const CompressJob& job) { return !output.empty() ? job.output==output : path.empty() || job.source==path; };
    std::lock_guard<std::mutex> hold(CompressLock);
    for(size_t i=CompressQueue.size();i-->0;) if(stops(CompressQueue[i])) CompressQueue.erase(CompressQueue.begin()+i);
    if(Compressing && stops(CompressNow)) CompressStop=true;
}

void CompressState(bool fresh, web::Reply& out) {
    std::vector<std::string> folders=Current().folders;
    bool look;
    { std::lock_guard<std::mutex> hold(CompressLock); look=fresh || Now()-ArchivesAt>=ArchiveSeconds; }
    if(look) {
        std::vector<ArchiveFile> found;
        for(size_t i=0;i<folders.size();++i) FindArchives(CleanFolder(folders[i]),found);
        std::lock_guard<std::mutex> hold(CompressLock);
        ArchivesFound.swap(found); ArchivesAt=Now();
    }
    static const char* const Steps[]={ "table", "compress", "check" };
    web::Json j;
    std::lock_guard<std::mutex> hold(CompressLock);
    j.Open('{').Set("busy",Compressing);
    if(Compressing) {
        j.Key("now").Open('{').Set("name",config::ToUtf8(CompressNow.name)).Set("source",config::ToUtf8(CompressNow.source));
        j.Set("output",config::ToUtf8(CompressNow.output)).Set("step",Steps[std::min(2,std::max(0,CompressAt.step.load()))]);
        j.Set("done",(unsigned long long)CompressAt.done.load()).Set("total",(unsigned long long)CompressAt.total.load());
        j.Set("seconds",Now()-CompressStarted).Set("stopping",CompressStop.load()).Close('}');
    }
    j.Key("queue").Open('[');
    for(size_t i=0;i<CompressQueue.size();++i)
        j.Open('{').Set("name",config::ToUtf8(CompressQueue[i].name)).Set("source",config::ToUtf8(CompressQueue[i].source)).Set("output",config::ToUtf8(CompressQueue[i].output)).Close('}');
    j.Close(']').Key("recent").Open('[');
    for(size_t i=CompressRecent.size();i-->0;) {
        const CompressDone& d=CompressRecent[i];
        j.Open('{').Set("name",config::ToUtf8(d.name)).Set("source",config::ToUtf8(d.source)).Set("output",config::ToUtf8(d.output));
        j.Set("ok",d.ok).Set("error",config::ToUtf8(d.error)).Set("seconds",d.seconds).Set("time",d.time);
        j.Set("image",(unsigned long long)d.result.imageBytes).Set("kept",(unsigned long long)d.result.keptBytes);
        j.Set("bytes",(unsigned long long)d.result.outputBytes).Set("whole",d.result.whole).Set("isoPlays",d.ok && IsoNextTo(d.output)).Close('}');
    }
    j.Close(']');
    // Free space on each game folder's drive, and room each archive's disc needs.
    j.Key("free").Open('[');
    for(size_t i=0;i<folders.size();++i)
        j.Open('{').Set("folder",config::ToUtf8(folders[i])).Set("bytes",(unsigned long long)FreeBytes(CleanFolder(folders[i]))).Close('}');
    j.Close(']');
    const U64 reserved=CompressReserved();
    j.Key("archives").Open('[');
    for(size_t i=0;i<ArchivesFound.size();++i) {
        const ArchiveFile& a=ArchivesFound[i];
        j.Open('{').Set("path",config::ToUtf8(a.path)).Set("size",(unsigned long long)a.size).Set("problem",config::ToUtf8(a.problem)).Key("discs").Open('[');
        for(size_t d=0;d<a.discs.size();++d) {
            FILE* there=fopen(a.outputs[d].c_str(),"rb");
            if(there) fclose(there);
            j.Open('{').Set("name",WithoutIso(a.discs[d].name)).Set("size",(unsigned long long)a.discs[d].size);
            std::string why;
            bool room=there || RoomFor(a.outputs[d],a.discs[d].size,reserved,why);
            j.Set("output",config::ToUtf8(a.outputs[d])).Set("done",there!=NULL).Set("planned",CompressPlanned(a.outputs[d]));
            // iso: its ISO is next to it already, and plays.
            j.Set("iso",IsoNextTo(a.outputs[d])).Set("need",(unsigned long long)RoomToCompress(a.discs[d].size)).Set("room",room).Set("noRoom",why).Close('}');
        }
        j.Close(']').Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

void LogSince(long long after, web::Reply& out) {
    web::Json j;
    j.Open('{').Key("lines").Open('[');
    std::lock_guard<std::mutex> hold(LogLock);
    size_t first=0;
    while(first<LogLines.size() && LogLines[first].id<=after) ++first;
    if(LogLines.size()-first>1000) first=LogLines.size()-1000;
    for(size_t i=first;i<LogLines.size();++i) j.Open('{').Set("id",LogLines[i].id).Set("text",config::ToUtf8(LogLines[i].text)).Close('}');
    j.Close(']').Set("last",LogCount).Close('}');
    out.body=j.Text();
}

// This computer and how NetDisc360 runs on it: for the log at start, the Log
// page's download and the About page.
std::vector<std::pair<std::string,std::string> > AppFacts() {
    Options o=Current();
    std::vector<std::pair<std::string,std::string> > f=nia::SystemFacts();
    std::string how;
#ifdef _WIN32
    how=InTray ? "Windows, in the notification area" : "Windows, in a console window";
#else
    how=InDocker ? "Docker" : "Linux";
#endif
    f.push_back(std::make_pair(std::string("NetDisc360"),std::string(NETDISC_VERSION)+(NETDISC_COMMIT[0] ? std::string(" (")+NETDISC_COMMIT+")" : std::string())+", built "+__DATE__+" "+__TIME__+", "+how));
    f.push_back(std::make_pair(std::string("Settings file"),o.configPath.empty() ? std::string("none (changes last until it stops)") : config::FromUtf8(o.configPath)));
    std::string logs;
    { std::lock_guard<std::mutex> hold(LogLock); logs=LogFolder; }
    f.push_back(std::make_pair(std::string("Log files"),logs.empty() ? std::string("none (on the dashboard only)") : config::FromUtf8(logs)));
    std::vector<std::string> addresses=PcAddresses();
    std::string list;
    for(size_t i=0;i<addresses.size();++i) list+=(i ? ", " : "")+addresses[i];
    f.push_back(std::make_pair(std::string("Addresses"),list.empty() ? std::string("none found") : list));
    f.push_back(std::make_pair(std::string("Ports"),"NetISO "+Number(o.port)+", dashboard "+Number(o.webPort)+(o.webLan || o.webAddress=="0.0.0.0" ? " (open to the network)" : " (this computer only)")));
    list.clear();
    for(size_t i=0;i<o.xboxes.size();++i) { char text[16]; AddressText(o.xboxes[i],text,sizeof(text)); list+=(i ? ", " : "")+std::string(text); }
    f.push_back(std::make_pair(std::string("Consoles"),list.empty() ? std::string("every console that connects") : list));
    for(size_t i=0;i<o.folders.size();++i) {
        std::string problem=nia::FolderProblem(o.folders[i]);
        char free[48] = "";
        if(problem.empty()) _snprintf_s(free,sizeof(free),_TRUNCATE,"%.1f GB free",FreeBytes(o.folders[i])/1073741824.0);
        f.push_back(std::make_pair(std::string("Game folder"),o.folders[i]+(problem.empty() ? std::string(": opens, ")+free : ": can't be opened, "+problem)));
    }
    if(o.folders.empty()) f.push_back(std::make_pair(std::string("Game folders"),std::string("none yet")));
    return f;
}

void LogFacts() {
    std::vector<std::pair<std::string,std::string> > f=AppFacts();
    std::string text="This computer:";
    for(size_t i=0;i<f.size();++i) text+="\n  "+f[i].first+": "+f[i].second;
    Log("%s",text.c_str());
}

void FactsJson(web::Reply& out) {
    std::vector<std::pair<std::string,std::string> > f=AppFacts();
    web::Json j;
    j.Open('{').Key("facts").Open('[');
    for(size_t i=0;i<f.size();++i) j.Open('{').Set("name",config::ToUtf8(f[i].first)).Set("value",config::ToUtf8(f[i].second)).Close('}');
    j.Close(']').Close('}');
    out.body=j.Text();
}

// The folder browser of the "Add a game folder" dialog -------------------------

bool ListFolders(const std::string& folder, std::vector<std::string>& out) {
#ifdef _WIN32
    WIN32_FIND_DATAA found;
    std::string pattern=folder+(folder[folder.size()-1]=='\\' ? "*" : "\\*");
    HANDLE search=FindFirstFileA(pattern.c_str(),&found);
    if(search==INVALID_HANDLE_VALUE) return false;
    do {
        if(!(found.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) || !strcmp(found.cFileName,".") || !strcmp(found.cFileName,"..")) continue;
        if(found.dwFileAttributes&(FILE_ATTRIBUTE_HIDDEN|FILE_ATTRIBUTE_SYSTEM)) continue;
        out.push_back(found.cFileName);
    } while(FindNextFileA(search,&found) && out.size()<5000);
    FindClose(search);
#else
    DIR* dir=opendir(folder.c_str());
    if(!dir) return false;
    while(struct dirent* d=readdir(dir)) {
        if(d->d_name[0]=='.' || out.size()>=5000) continue;
        if(config::IsFolder((folder=="/" ? folder : folder+"/")+d->d_name)) out.push_back(d->d_name);
    }
    closedir(dir);
#endif
    std::sort(out.begin(),out.end(),[](const std::string& a, const std::string& b) { return _stricmp(a.c_str(),b.c_str())<0; });
    return true;
}

std::string Child(const std::string& folder, const std::string& name) {
    char last=folder[folder.size()-1];
#ifdef _WIN32
    return folder+(last=='\\' || last=='/' ? "" : "\\")+name;
#else
    return folder+(last=='/' ? "" : "/")+name;
#endif
}

// Whether a folder looks like it has games: an ISO, an extracted game's
// default.xex or a GOD package's 00007000 folder, within depth levels.
bool HasGames(const std::string& folder, int depth) {
    std::vector<std::string> folders;
#ifdef _WIN32
    WIN32_FIND_DATAA found;
    HANDLE search=FindFirstFileA(Child(folder,"*").c_str(),&found);
    if(search==INVALID_HANDLE_VALUE) return false;
    bool games=false;
    do {
        std::string name=found.cFileName;
        if(name=="." || name=="..") continue;
        if(found.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            if(!_stricmp(name.c_str(),"00007000")) games=true;
            else folders.push_back(name);
        } else games=(name.size()>4 && !_stricmp(name.c_str()+name.size()-4,".iso")) || IsCsoName(name) || !_stricmp(name.c_str(),"default.xex");
    } while(!games && FindNextFileA(search,&found));
    FindClose(search);
#else
    DIR* dir=opendir(folder.c_str());
    if(!dir) return false;
    bool games=false;
    while(struct dirent* d=readdir(dir)) {
        std::string name=d->d_name;
        if(name=="." || name=="..") continue;
        if(config::IsFolder(Child(folder,name))) {
            if(name=="00007000") games=true;
            else folders.push_back(name);
        } else if((name.size()>4 && !_stricmp(name.c_str()+name.size()-4,".iso")) || IsCsoName(name) || !_stricmp(name.c_str(),"default.xex")) games=true;
        if(games) break;
    }
    closedir(dir);
#endif
    for(size_t i=0;i<folders.size() && !games && depth>0 && i<200;++i) games=HasGames(Child(folder,folders[i]),depth-1);
    return games;
}

void Place(web::Json& j, const std::string& name, const std::string& path) {
    if(config::IsFolder(path)) j.Open('{').Set("name",config::ToUtf8(name)).Set("path",config::ToUtf8(path)).Close('}');
}

void Browse(const std::string& asked, web::Reply& out) {
    std::string path=asked.empty() ? std::string() : CleanFolder(config::FromUtf8(asked));
    web::Json j;
    j.Open('{');
    j.Key("places").Open('[');
#ifdef _WIN32
    char drives[256];
    DWORD n=GetLogicalDriveStringsA(sizeof(drives),drives);
    for(const char* d=drives;n && n<sizeof(drives) && *d;d+=strlen(d)+1) Place(j,std::string(d,2),d);
    if(const char* home=getenv("USERPROFILE")) {
        static const char* const names[]={"Desktop","Downloads","Documents","Videos"};
        for(int i=0;i<4;++i) Place(j,names[i],Child(home,names[i]));
    }
    if(path.empty()) {
        j.Close(']').Set("path","").Set("parent","").Key("folders").Open('[');
        for(const char* d=drives;n && n<sizeof(drives) && *d;d+=strlen(d)+1) j.String(std::string(d,2)+"\\");
        j.Close(']').Set("games",false).Set("separator","\\").Close('}');
        out.body=j.Text();
        return;
    }
#else
    Place(j,"/","/");
    Place(j,"/games","/games");
    Place(j,"/mnt","/mnt");
    Place(j,"/media","/media");
    if(const char* home=getenv("HOME")) Place(j,"Home",home);
    if(path.empty()) path="/";
#endif
    j.Close(']');
    std::vector<std::string> folders;
    if(!ListFolders(path,folders)) { out.Error(404,"Can't open "+config::ToUtf8(path)+"."); return; }
    std::string parent;
    size_t cut=path.find_last_of("/\\");
#ifdef _WIN32
    if(path.size()>3 && cut!=std::string::npos) parent=CleanFolder(path.substr(0,cut));
#else
    if(path!="/" && cut!=std::string::npos) parent=cut ? path.substr(0,cut) : "/";
#endif
    j.Set("path",config::ToUtf8(path)).Set("parent",config::ToUtf8(parent));
    j.Key("folders").Open('[');
    for(size_t i=0;i<folders.size();++i) j.String(config::ToUtf8(folders[i]));
    j.Close(']').Set("games",HasGames(path,2));
#ifdef _WIN32
    j.Set("separator","\\");
#else
    j.Set("separator","/");
#endif
    j.Close('}');
    out.body=j.Text();
}

// Changes from the dashboard ---------------------------------------------------

bool Text(const web::Value& v, const char* key, std::string& out) {
    const web::Value* f=v.Get(key);
    if(!f || f->type!=web::Value::String) return false;
    out=f->text;
    return true;
}

bool Bool(const web::Value& v, const char* key, bool& out) {
    const web::Value* f=v.Get(key);
    if(!f || f->type!=web::Value::Bool) return false;
    out=f->boolean;
    return true;
}

// The setup wizard ---------------------------------------------------------------

// Finding consoles: every address of the /24 around this computer's (or the
// one asked for) is tried on Aurora's FTP port and xbdm's (730), and what
// greets there tells an Xbox: Aurora's FtpDll, another Xbox FTP server, or
// xbdm's "201- connected". The Xbox answers no ICMP ping, so it's TCP.
const int XbdmPort = 730;
struct Probe { DWORD address; int port; SOCKET s; bool open; std::string greeting; };

void ProbeBatch(std::vector<Probe>& batch, int timeoutMs) {
    for(size_t i=0;i<batch.size();++i) {
        Probe& p=batch[i];
        p.s=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        if(p.s==INVALID_SOCKET) continue;
        u_long nonblocking=1;
        ioctlsocket(p.s,FIONBIO,&nonblocking);
        sockaddr_in to; memset(&to,0,sizeof(to)); to.sin_family=AF_INET; to.sin_addr.s_addr=p.address; to.sin_port=htons(u_short(p.port));
        int status=connect(p.s,reinterpret_cast<sockaddr*>(&to),sizeof(to)) ? WSAGetLastError() : 0;
        if(status && status!=WSAEWOULDBLOCK) { closesocket(p.s); p.s=INVALID_SOCKET; }
        else if(!status) p.open=true;
    }
    // Connected, then greeted: each within the time left.
    double until=Now()+timeoutMs/1000.0;
    for(int phase=0;phase<2;++phase) {
        for(;;) {
            fd_set set,failed; FD_ZERO(&set); FD_ZERO(&failed);
            int waiting=0;
            for(size_t i=0;i<batch.size();++i) {
                Probe& p=batch[i];
                if(p.s==INVALID_SOCKET || (phase==0 ? p.open : !p.open || !p.greeting.empty())) continue;
                FD_SET(p.s,&set); FD_SET(p.s,&failed); ++waiting;
            }
            double left=until-Now();
            if(!waiting || left<=0) break;
            timeval interval={0,long(std::min(left,0.1)*1e6)};
            int rc=phase==0 ? select(0,NULL,&set,&failed,&interval) : select(0,&set,NULL,&failed,&interval);
            if(rc==SOCKET_ERROR) break;
            for(size_t i=0;i<batch.size() && rc>0;++i) {
                Probe& p=batch[i];
                if(p.s==INVALID_SOCKET) continue;
                if(FD_ISSET(p.s,&failed)) { closesocket(p.s); p.s=INVALID_SOCKET; continue; }
                if(!FD_ISSET(p.s,&set)) continue;
                if(phase==0) {
                    int error=0; int length=sizeof(error);
                    if(getsockopt(p.s,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&error),&length) || error) { closesocket(p.s); p.s=INVALID_SOCKET; }
                    else p.open=true;
                } else {
                    char text[200];
                    int got=recv(p.s,text,sizeof(text)-1,0);
                    if(got<=0) { closesocket(p.s); p.s=INVALID_SOCKET; continue; }
                    p.greeting.assign(text,size_t(got));
                }
            }
        }
        until=Now()+timeoutMs/1000.0;  // The greeting gets its own time.
    }
    for(size_t i=0;i<batch.size();++i) if(batch[i].s!=INVALID_SOCKET) { closesocket(batch[i].s); batch[i].s=INVALID_SOCKET; }
}

bool Has(const std::string& text, const char* word) {
    std::string lower=text;
    for(size_t i=0;i<lower.size();++i) lower[i]=char(tolower((unsigned char)lower[i]));
    return lower.find(word)!=std::string::npos;
}

void FindConsoles(const web::Value& body, web::Reply& out) {
    Options o=Current();
    std::vector<std::string> own=PcAddresses();
    std::string around;
    Text(body,"around",around);
    std::vector<DWORD> networks;
    if(!around.empty()) {
        DWORD a=inet_addr(around.c_str());
        if(a==INADDR_NONE) { out.Error(400,"\""+around+"\" isn't an IPv4 address like 192.168.1.20."); return; }
        networks.push_back(htonl(ntohl(a)&0xFFFFFF00));
    }
    for(size_t i=0;i<own.size() && around.empty();++i) {
        DWORD net=htonl(ntohl(inet_addr(own[i].c_str()))&0xFFFFFF00);
        if(std::find(networks.begin(),networks.end(),net)==networks.end()) networks.push_back(net);
    }
    if(networks.size()>4) networks.resize(4);
    std::vector<Probe> probes;
    for(size_t n=0;n<networks.size();++n)
        for(DWORD host=1;host<255;++host) {
            DWORD address=htonl(ntohl(networks[n])+host);
            char text[16]; AddressText(address,text,sizeof(text));
            if(std::find(own.begin(),own.end(),std::string(text))!=own.end()) continue;
            int ports[2]={o.ftpPort,XbdmPort};
            for(int k=0;k<2;++k) { Probe p={address,ports[k],INVALID_SOCKET,false,std::string()}; probes.push_back(p); }
        }
    // Winsock's select takes 64 sockets at most; a few batches at once.
    const size_t Batch=48;
    std::vector<std::thread> threads;
    std::atomic<size_t> next(0);
    for(int t=0;t<6;++t) threads.push_back(std::thread([&]() {
        for(size_t at;(at=next.fetch_add(Batch))<probes.size();) {
            std::vector<Probe> batch(probes.begin()+at,probes.begin()+std::min(probes.size(),at+Batch));
            ProbeBatch(batch,800);
            std::copy(batch.begin(),batch.end(),probes.begin()+at);
        }
    }));
    for(size_t t=0;t<threads.size();++t) threads[t].join();
    struct Found { DWORD address; bool aurora, ftp, xbdm; };
    std::vector<Found> found;
    for(size_t i=0;i<probes.size();++i) {
        const Probe& p=probes[i];
        if(!p.open || p.greeting.empty()) continue;
        bool aurora=p.port==o.ftpPort && Has(p.greeting,"ftpdll");
        bool ftp=p.port==o.ftpPort && !aurora && !p.greeting.compare(0,3,"220") && (Has(p.greeting,"xbox") || Has(p.greeting,"aurora") || Has(p.greeting,"fastftp"));
        bool xbdm=p.port==XbdmPort && !p.greeting.compare(0,3,"201");
        if(!aurora && !ftp && !xbdm) continue;
        size_t k=0;
        while(k<found.size() && found[k].address!=p.address) ++k;
        if(k==found.size()) { Found f={p.address,false,false,false}; found.push_back(f); }
        found[k].aurora=found[k].aurora || aurora; found[k].ftp=found[k].ftp || ftp; found[k].xbdm=found[k].xbdm || xbdm;
    }
    web::Json j;
    j.Open('{').Key("networks").Open('[');
    for(size_t n=0;n<networks.size();++n) { char text[16]; AddressText(networks[n],text,sizeof(text)); j.String(std::string(text)+"/24"); }
    j.Close(']').Key("found").Open('[');
    for(size_t i=0;i<found.size();++i) {
        char text[16]; AddressText(found[i].address,text,sizeof(text));
        j.Open('{').Set("address",text).Set("aurora",found[i].aurora).Set("ftp",found[i].ftp).Set("xbdm",found[i].xbdm)
         .Set("known",ConsoleIfKnown(found[i].address)!=NULL).Close('}');
    }
    j.Close(']').Close('}');
    Log("Looked for consoles on %s: %s.",Count(int(networks.size()),"network","networks").c_str(),Count(int(found.size()),"found","found").c_str());
    out.body=j.Text();
}

// A console found on the network, or typed in: it's listed and gets its game
// folders like one whose NetISO connected.
bool AddConsole(const web::Value& body, std::string& error) {
    std::string text;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { error="Send the console's IPv4 address, like 192.168.1.30."; return false; }
    bool added;
    if(!ConsoleAt(address,&added)) { error="That's this computer."; return false; }
    if(added) Log("Xbox %s added on the dashboard.",text.c_str());
    ++PushGeneration;
    return true;
}

// DashLaunch's device names in launch.ini, as Aurora's FTP server has them.
std::string FtpPath(std::string path) {
    for(size_t i=0;i<path.size();++i) if(path[i]=='\\') path[i]='/';
    size_t colon=path.find(':');
    if(colon==std::string::npos) return std::string();
    std::string device=path.substr(0,colon), rest=path.substr(colon+1);
    std::string lower=device;
    for(size_t i=0;i<lower.size();++i) lower[i]=char(tolower((unsigned char)lower[i]));
    if(lower=="usb") device="Usb0";
    else if(lower=="hdd") device="Hdd1";
    else if(lower=="usbmu" || lower=="usbmu0") device="UsbMu0";
    if(rest.empty() || rest[0]!='/') rest="/"+rest;
    return "/"+device+rest;
}

std::string Trim(const std::string& text) {
    size_t a=text.find_first_not_of(" \t\r\n\xEF\xBB\xBF"), b=text.find_last_not_of(" \t\r\n");
    return a==std::string::npos ? std::string() : text.substr(a,b-a+1);
}

// DashLaunch's launch.ini on the console: the first one DashLaunch reads
// (USB before the hard drive), its default dashboard and its plugins by slot.
struct LaunchIni { std::string path, defaultPath, text; std::vector<std::pair<int,std::string> > plugins; };
// listFirst: each drive's listing tells where launch.ini is before it's read
// (a read of a file that isn't there can stall FtpDll's next one); without
// it, each place is tried in turn, as the setup wizard does.
bool ReadLaunchIni(FtpClient& ftp, LaunchIni& ini, bool listFirst) {
    static const char* const drives[]={"/Usb0","/Usb1","/Usb2","/Hdd1"};
    std::vector<unsigned char> data;
    ini=LaunchIni();
    for(size_t i=0;i<sizeof(drives)/sizeof(drives[0]) && ini.path.empty();++i) {
        std::string place=std::string(drives[i])+"/launch.ini";
        if(listFirst) {
            std::vector<FtpEntry> entries;
            bool there=false;
            if(!ftp.Enters(drives[i])) { if(ftp.Code()/100==5) continue; return false; }
            if(!ftp.List(drives[i],entries)) return false;
            for(size_t k=0;k<entries.size() && !there;++k) there=!entries[k].folder && !_stricmp(entries[k].name.c_str(),"launch.ini");
            if(!there) continue;
            if(!ftp.Retrieve(place.c_str(),data,256<<10)) return false;
            ini.path=place;
        }
        else if(ftp.Retrieve(place.c_str(),data,256<<10)) ini.path=place;
        else if(!ftp.Missing()) ftp.Close();  // Not there is fine; anything else starts over.
    }
    if(ini.path.empty()) return true;
    std::string file(data.begin(),data.end()), section;
    ini.text=file;
    for(size_t at=0;at<file.size();) {
        size_t end=file.find('\n',at);
        if(end==std::string::npos) end=file.size();
        std::string line=Trim(file.substr(at,end-at));
        at=end+1;
        size_t comment=line.find(';');
        if(comment!=std::string::npos) line=Trim(line.substr(0,comment));
        if(line.empty() || line[0]=='#') continue;
        if(line[0]=='[') { section=Lower(line); continue; }
        size_t equals=line.find('=');
        if(equals==std::string::npos) continue;
        std::string key=Lower(Trim(line.substr(0,equals))), value=Trim(line.substr(equals+1));
        if(section=="[paths]" && key=="default") ini.defaultPath=value;
        if(section=="[plugins]" && key.size()==7 && !key.compare(0,6,"plugin") && key[6]>='1' && key[6]<='9' && !value.empty())
            ini.plugins.push_back(std::make_pair(key[6]-'0',value));
    }
    return true;
}

// What a plugin in launch.ini is, by its file name: tiles (NetDisc360.xex,
// the disc drive too since it took over from NetISO.xex; NetIsoTiles.xex
// before), netiso, usbnet (a USB network adapter's driver: NetUsb360, or
// UsbNet360 and CUsbEnet before it) or other.
const char* PluginKind(const std::string& name) {
    std::string lower=Lower(name);
    return lower.find("netdisc360")!=std::string::npos || lower.find("netisotiles")!=std::string::npos ? "tiles" : lower.find("netiso")!=std::string::npos ? "netiso"
         : lower.find("netusb")!=std::string::npos || lower.find("usbnet")!=std::string::npos || lower.find("cusbenet")!=std::string::npos ? "usbnet" : "other";
}

// Adds this computer's addresses now to OwnAddresses.
void NoteOwnAddresses() {
    std::vector<std::string> now=PcAddresses();
    bool changed=false;
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        for(size_t i=0;i<now.size();++i) {
            if(std::find(OwnAddresses.begin(),OwnAddresses.end(),now[i])!=OwnAddresses.end()) continue;
            OwnAddresses.push_back(now[i]);
            changed=true;
        }
        while(OwnAddresses.size()>OwnAddressesKept) OwnAddresses.erase(OwnAddresses.begin());
    }
    if(changed) Save();
}

// The server NetDisc360.xex's drive connects to, read over FTP as the plugin
// reads it: server= in the first NetDisc360.ini (or NetIsoTiles.ini, its old
// name) of the plugin's folder and the roots of Usb0: and Hdd1:, else the
// first line of NetISO.xex.txt next to the plugin or on those roots. from is
// the file it came from, empty if none names one.
std::string PluginServerOnConsole(FtpClient& ftp, const std::string& folder, std::string& from) {
    std::vector<unsigned char> data;
    std::vector<std::string> inis;
    static const char* const names[]={"NetDisc360.ini","NetIsoTiles.ini"};
    for(int n=0;n<2;++n) {
        inis.push_back(folder+names[n]);
        inis.push_back(std::string("/Usb0/")+names[n]);
        inis.push_back(std::string("/Hdd1/")+names[n]);
    }
    from.clear();
    for(size_t i=0;i<inis.size();++i) {
        if(!ftp.Retrieve(inis[i].c_str(),data,64<<10)) { if(!ftp.Missing()) ftp.Close(); continue; }
        // The plugin reads the first one there is, with or without server=.
        std::string file(data.begin(),data.end());
        for(size_t at=0;at<file.size();) {
            size_t end=file.find('\n',at);
            if(end==std::string::npos) end=file.size();
            std::string line=Trim(file.substr(at,end-at));
            at=end+1;
            size_t equals=line.find('=');
            if(equals==std::string::npos) continue;
            std::string key=Trim(line.substr(0,equals));
            for(size_t k=0;k<key.size();++k) key[k]=char(tolower((unsigned char)key[k]));
            if(key!="server") continue;
            std::string value=Trim(line.substr(equals+1));
            from=inis[i];
            return value.substr(0,value.find(':'));
        }
        break;
    }
    const std::string txts[]={folder+"NetISO.xex.txt","/Hdd1/netiso.xex.txt","/Usb0/netiso.xex.txt"};
    for(size_t i=0;i<3;++i) {
        if(!ftp.Retrieve(txts[i].c_str(),data,4096)) { if(!ftp.Missing()) ftp.Close(); continue; }
        std::string text(data.begin(),data.end());
        from=txts[i];
        return Trim(text.substr(0,text.find_first_of("\r\n")));
    }
    return std::string();
}

// A router can give this computer a new address (after a restart, say), and
// the file on the console that names the server (NetDisc360.ini's server=
// for NetDisc360.xex's drive, NetISO.xex.txt for NetISO.xex) still names the
// old one: the console finds no server. Before a push the file is made to
// name this computer again when the console has no connection here and sent
// nothing for a while, the file names an address this computer had before
// but not now, no NetISO server answers there, and this computer reaches the
// console from an address on the console's own network (not Docker's). The
// plugins read the file as the console starts, so it needs a restart then.
std::string BuiltInPluginSha();
const double FollowQuietSeconds = 600;
// server= in the example NetDisc360.ini released with the plugin
// (store/NetDisc360.ini): a placeholder, not a server.
const char ExampleServer[]="192.168.1.1";
void FollowAddress(Console& console, PushState& s, FtpClient& ftp, const Options& o) {
    long long seen=console.seenAt;
    if(console.connections>0 || (seen>=0 && Now()*1000-seen<FollowQuietSeconds*1000)) return;
    // A step before may have dropped the connection (a failed command does).
    DWORD here=ftp.Open() ? ftp.LocalAddress() : 0;
    if(!here || (ntohl(here)^ntohl(console.address))>>8) return;
    LaunchIni ini;
    if(!ReadLaunchIni(ftp,ini,true)) return;
    char now[16]; AddressText(here,now,sizeof(now));
    std::vector<std::string> current=PcAddresses(), done;
    for(size_t i=0;i<ini.plugins.size();++i) {
        std::string plugin=FtpPath(ini.plugins[i].second);
        if(plugin.empty()) continue;
        const char* kind=PluginKind(plugin.substr(plugin.rfind('/')+1));
        std::string path, old;
        if(!strcmp(kind,"netiso")) {
            path=plugin+".txt";
            std::string folder=path.substr(0,path.rfind('/')), name=path.substr(path.rfind('/')+1);
            std::vector<FtpEntry> entries;
            bool there=false;
            if(!ftp.List(folder.empty() ? "/" : folder.c_str(),entries)) return;
            for(size_t k=0;k<entries.size() && !there;++k) there=!entries[k].folder && !_stricmp(entries[k].name.c_str(),name.c_str());
            if(!there) continue;
        }
        else if(!strcmp(kind,"tiles")) {
            PluginServerOnConsole(ftp,plugin.substr(0,plugin.rfind('/')+1),path);
            if(path.empty()) continue;
        }
        else continue;
        if(std::find(done.begin(),done.end(),Lower(path))!=done.end()) continue;
        done.push_back(Lower(path));
        std::vector<unsigned char> data;
        if(!ftp.Retrieve(path.c_str(),data,64<<10)) { if(!ftp.Missing()) return; continue; }
        std::string text(data.begin(),data.end()), file=path.substr(path.rfind('/')+1);
        // Where the address is: NetISO.xex.txt's first line, or the value of
        // an .ini's server= (an address, and maybe :port after it).
        size_t at=0, end=text.find_first_of("\r\n");
        if(Lower(file).find(".ini")!=std::string::npos) {
            for(at=0;at<text.size();at=end+1) {
                end=text.find('\n',at); if(end==std::string::npos) end=text.size();
                size_t equals=text.find('=',at);
                if(equals<end && Lower(Trim(text.substr(at,equals-at)))=="server") { at=equals+1; break; }
            }
            if(at>=text.size()) continue;
        }
        if(end==std::string::npos) end=text.size();
        while(at<end && (text[at]==' ' || text[at]=='\t')) ++at;
        size_t stop=text.find_first_of(": \t\r\n",at);
        if(stop==std::string::npos || stop>end) stop=end;
        old=text.substr(at,stop-at);
        DWORD before=inet_addr(old.c_str());
        bool had;
        { std::lock_guard<std::mutex> hold(SettingsLock); had=std::find(OwnAddresses.begin(),OwnAddresses.end(),old)!=OwnAddresses.end(); }
        // The example NetDisc360.ini on the release names ExampleServer
        // until it's filled in: it gets this computer's address the same way.
        if(old==ExampleServer) had=true;
        if(old==now || before==INADDR_NONE || !before || !had || std::find(current.begin(),current.end(),old)!=current.end()) continue;
        IsvrClient probe(3);
        if(probe.Connect(before,o.port,3) && probe.Ping()) {
            if(s.followed!=old) XboxLog(console,"its %s names %s, an address this computer had, where a NetISO server answers now; it's left as it is.",file.c_str(),old.c_str());
            s.followed=old;
            continue;
        }
        std::string fixed=text.substr(0,at)+now+text.substr(stop);
        if(!StoreChecked(ftp,path,fixed)) { XboxLog(console,"couldn't write %s: %s",path.c_str(),ftp.Error()); return; }
        XboxLog(console,"its %s (%s) named %s, %s; it names %s now. Restart the Xbox so it reads it.",file.c_str(),path.c_str(),old.c_str(),
                old==ExampleServer ? "the example address it came with" : "this computer's address before",now);
        XboxEvent(console,EventWarning,std::string("Restart the Xbox: it looks for this PC at its new address, ")+now);
#ifdef _WIN32
        if(InTray) Notify("Restart your Xbox",std::string("This PC's address changed to ")+now+". "+console.text+" was told; restart the Xbox so it finds the games again.","#consoles");
#endif
    }
}


// What the console has: Aurora's FTP login works, Aurora and the game folder
// are where the settings say, and DashLaunch's launch.ini loads NetDisc360.xex
// (NetIsoTiles.xex before) and NetISO.xex if it's still used (with
// NetISO.xex.txt naming this computer), each file's SHA-256 for the dashboard
// to match with the releases.
// Aurora's scan paths: settings.db's ScanPaths (Path under a drive, DeviceId,
// Depth), each drive named by content.db's MountedDevices (DeviceId,
// DeviceName: Hdd1, Usb0...), as FTP paths with their depth. False, with
// why in error, if the databases couldn't be read.
struct ScanPath { std::string path; int depth; };
bool AuroraScanPaths(FtpClient& ftp, const Options& o, std::vector<ScanPath>& out, std::string& error) {
    out.clear();
    std::string folder=o.aurora+"/Data/Databases";
    std::vector<FtpEntry> files;
    // Listed first: a read of a file that isn't there can stall FtpDll's next one.
    if(!ftp.List(folder.c_str(),files)) { error="Couldn't list "+folder+": "+ftp.Error(); return false; }
    std::string settingsName, contentName;
    for(size_t i=0;i<files.size();++i) {
        if(!_stricmp(files[i].name.c_str(),"settings.db")) settingsName=files[i].name;
        if(!_stricmp(files[i].name.c_str(),"content.db")) contentName=files[i].name;
    }
    if(settingsName.empty() || contentName.empty()) { error="Aurora's databases aren't in "+folder+"."; return false; }
    std::vector<unsigned char> settings, content;
    if(!ftp.Retrieve((folder+"/"+settingsName).c_str(),settings,64<<20) || !ftp.Retrieve((folder+"/"+contentName).c_str(),content,256<<20)) {
        error=std::string("Couldn't read Aurora's databases: ")+ftp.Error(); return false;
    }
    auto text=[](const SqlValue& v) { return v.null ? std::string() : !v.text.empty() ? v.text : std::to_string(v.number); };
    std::vector<std::vector<SqlValue> > devices, paths;
    std::vector<std::string> columns;
    columns.push_back("DeviceId"); columns.push_back("DeviceName");
    if(!ReadSqlTable(content,"MountedDevices",columns,devices,error)) { error="content.db: "+error; return false; }
    std::map<std::string,std::string> names;
    for(size_t i=0;i<devices.size();++i) names[text(devices[i][0])]=text(devices[i][1]);
    columns.clear(); columns.push_back("Path"); columns.push_back("DeviceId"); columns.push_back("Depth");
    if(!ReadSqlTable(settings,"ScanPaths",columns,paths,error)) { error="settings.db: "+error; return false; }
    for(size_t i=0;i<paths.size();++i) {
        std::map<std::string,std::string>::const_iterator d=names.find(text(paths[i][1]));
        if(d==names.end() || d->second.empty()) continue;
        std::string relative=text(paths[i][0]);
        for(size_t k=0;k<relative.size();++k) if(relative[k]=='\\') relative[k]='/';
        while(!relative.empty() && relative[0]=='/') relative.erase(0,1);
        while(!relative.empty() && relative.back()=='/') relative.pop_back();
        ScanPath p;
        p.path="/"+d->second+(relative.empty() ? std::string() : "/"+relative);
        p.depth=paths[i][2].null ? 1 : std::max(1,int(paths[i][2].number));
        out.push_back(p);
    }
    return true;
}

// Whether a scan path finds a game whose default.xex is in a folder of folder.
bool ScansGamesIn(const std::vector<ScanPath>& paths, const std::string& folder) {
    auto levels=[](const std::string& p) { int n=0; for(size_t i=0;i<p.size();++i) n+=p[i]=='/'; return n; };
    for(size_t i=0;i<paths.size();++i) {
        const std::string& p=paths[i].path;
        bool inside=!_stricmp(p.c_str(),folder.c_str()) || (folder.size()>p.size() && !_strnicmp(folder.c_str(),p.c_str(),p.size()) && folder[p.size()]=='/');
        if(inside && levels(folder)+1-levels(p)<=paths[i].depth) return true;
    }
    return false;
}

void CheckConsole(const web::Value& body, web::Reply& out) {
    Options o=Current();
    std::string text, user=o.ftpUser, password=o.ftpPassword;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { out.Error(400,"Send the console's IPv4 address, like 192.168.1.30."); return; }
    // The wizard tries a login before saving it.
    if(Text(body,"ftpUser",user) && user.empty()) user=o.ftpUser;
    if(!Text(body,"ftpPassword",password) || password.empty()) password=o.ftpPassword;
    if(std::find_if(user.begin(),user.end(),[](char c) { return (unsigned char)c<' '; })!=user.end() ||
       std::find_if(password.begin(),password.end(),[](char c) { return (unsigned char)c<' '; })!=password.end()) { out.Error(400,"That can't have a line break or tab in it."); return; }
    Busy busy(ConsoleIfKnown(address));
    FtpClient ftp(address,o.ftpPort,user.c_str(),password.c_str(),8);
    web::Json j;
    j.Open('{').Set("address",text);
    if(!ftp.Greets()) {
        j.Set("ftp",false).Close('}');
        out.body=j.Text();
        return;
    }
    j.Set("ftp",true);
    if(!ftp.Open()) {
        j.Set("login",false).Set("error",std::string(ftp.Error())).Close('}');
        out.body=j.Text();
        return;
    }
    bool aurora=ftp.Exists(o.aurora.c_str());
    j.Set("login",true).Set("aurora",aurora).Set("gameFolder",ftp.Exists(o.xboxFolder.c_str()));
    // Whether Aurora scans the game folders, and Hdd1:\Games (where Copy to Xbox puts original Xbox games).
    std::vector<ScanPath> scans;
    std::string scanError;
    if(aurora && AuroraScanPaths(ftp,o,scans,scanError)) {
        j.Key("scanPaths").Open('[');
        for(size_t i=0;i<scans.size();++i) j.Open('{').Set("path",scans[i].path).Set("depth",scans[i].depth).Close('}');
        j.Close(']').Set("scansGames",ScansGamesIn(scans,o.xboxFolder)).Set("scansHddGames",ScansGamesIn(scans,"/Hdd1/Games"));
    } else if(aurora) j.Set("scanError",scanError);
    LaunchIni ini;
    ReadLaunchIni(ftp,ini,false);
    j.Set("launchIni",ini.path).Set("default",ini.defaultPath);
    const std::vector<std::pair<int,std::string> >& plugins=ini.plugins;
    std::vector<unsigned char> data;
    j.Key("plugins").Open('[');
    std::vector<std::string> addresses=PcAddresses();
    for(size_t i=0;i<plugins.size();++i) {
        std::string path=FtpPath(plugins[i].second), name=path.substr(path.rfind('/')+1);
        const char* kind=PluginKind(name);
        j.Open('{').Set("slot",plugins[i].first).Set("path",plugins[i].second).Set("name",name).Set("kind",kind);
        bool found=!path.empty() && ftp.Retrieve(path.c_str(),data,16<<20);
        if(!found && !ftp.Missing()) ftp.Close();
        j.Set("found",found);
        std::string sha=found ? web::Sha256Hex(std::string(data.begin(),data.end())) : std::string();
        if(found) j.Set("size",(long long)data.size()).Set("sha256",sha);
        // NetDisc360.xex: whether it is the one this server carries (its
        // version, since releases ship the plugin only inside a 7z now).
        if(found && !strcmp(kind,"tiles")) j.Set("sameAsServer",sha==BuiltInPluginSha());
        // NetDisc360.xex's own drive: the server it connects to, found where
        // the plugin looks (plugin/main.cpp, PluginServer).
        if(found && !strcmp(kind,"tiles")) {
            std::string folder=path.substr(0,path.rfind('/')+1), from, server=PluginServerOnConsole(ftp,folder,from);
            j.Set("txt",!from.empty()).Set("server",server).Set("serverFrom",from)
             .Set("here",!server.empty() && std::find(addresses.begin(),addresses.end(),server)!=addresses.end());
        }
        // NetISO.xex.txt: the address of the server NetISO connects to.
        if(found && !strcmp(kind,"netiso")) {
            std::vector<unsigned char> txt;
            bool has=ftp.Retrieve((path+".txt").c_str(),txt,4096);
            if(!has && !ftp.Missing()) ftp.Close();
            std::string server=Trim(std::string(txt.begin(),txt.end()));
            j.Set("txt",has).Set("server",server)
             .Set("here",has && std::find(addresses.begin(),addresses.end(),server)!=addresses.end());
        }
        j.Close('}');
    }
    j.Close(']');
    Console* known=ConsoleIfKnown(address);
    j.Set("connected",known && known->seenAt>=0).Close('}');
    ftp.Close();
    out.body=j.Text();
}

// POST /api/consoles/art {address, repair, folders}: the console's tiles with
// no art, and with repair, renames their folders (or those in folders) so
// Aurora fetches it again.
void ConsoleArt(const web::Value& body, web::Reply& out) {
    Options o=Current();
    std::string text;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { out.Error(400,"Send the console's IPv4 address, like 192.168.1.30."); return; }
    bool repair=false;
    Bool(body,"repair",repair);
    std::set<std::string> only;
    if(const web::Value* list=body.Get("folders"))
        for(size_t i=0;i<list->items.size();++i) if(list->items[i].type==web::Value::String) only.insert(list->items[i].text);
    Console* console=ConsoleIfKnown(address);
    if(!console) { out.Error(404,"No console with that address has used this server."); return; }
    if(PlaysNow(*console)) { out.Error(409,"It's playing a game. Aurora's FTP server is back once it's in Aurora again."); return; }
    Busy busy(console);
    FtpClient ftp(address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { out.Error(502,std::string("Aurora doesn't answer: ")+ftp.Error()); return; }
    std::vector<FtpEntry> folders;
    std::vector<ArtlessTile> tiles;
    std::string error;
    if(!FindArtless(ftp,o,folders,tiles,error)) { ftp.Close(); out.Error(502,error); return; }
    std::vector<std::pair<std::string,std::string> > renamed;
    if(repair) RepairArt(*console,ftp,o,folders,tiles,only,renamed,error);
    else XboxLog(*console,"%s in Aurora without art.",Count(int(tiles.size()),"tile","tiles").c_str());
    ftp.Close();
    web::Json j;
    j.Open('{').Set("address",text).Key("tiles").Open('[');
    for(size_t i=0;i<tiles.size();++i) j.Open('{').Set("folder",tiles[i].folder).Set("title",tiles[i].title).Close('}');
    j.Close(']').Key("renamed").Open('[');
    for(size_t i=0;i<renamed.size();++i) j.Open('{').Set("from",renamed[i].first).Set("to",renamed[i].second).Close('}');
    j.Close(']');
    if(!error.empty()) j.Set("error",error);
    j.Close('}');
    out.body=j.Text();
}

// How fast the network between this server and a console is: a test file
// written to the console over Aurora's FTP (the direction games stream in)
// and read back, then deleted. It measures the cable, the switch and the
// console's network port or USB adapter together, so a slow link shows up
// without starting a game. Not while it plays, or while its game folders are
// being written.
const int SpeedTestBytes = 32<<20;
void SpeedTest(const web::Value& body, web::Reply& out) {
    Options o=Current();
    std::string text;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { out.Error(400,"Send the console's IPv4 address, like 192.168.1.30."); return; }
    Console* console=ConsoleIfKnown(address);
    if(!console) { out.Error(404,"No console with that address has used this server."); return; }
    if(PlaysNow(*console)) { out.Error(409,"It's playing a game. Test once it's back in Aurora."); return; }
    std::unique_lock<std::mutex> busy(SyncLock,std::try_to_lock);
    if(!busy.owns_lock()) { out.Error(409,"A console's game folders are being written right now; try again in a moment."); return; }
    FtpClient ftp(address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!ftp.Open()) { out.Error(502,std::string("Aurora doesn't answer: ")+ftp.Error()); return; }
    std::string folder=XboxAppFolder(o);
    EnsureFolders(ftp,folder);
    std::string path=folder+"/speed-test.tmp";
    std::vector<unsigned char> data(SpeedTestBytes);
    for(size_t i=0;i<data.size();++i) data[i]=(unsigned char)(i*2654435761u>>24);  // Not all zeros, should anything compress.
    double started=Now();
    bool sent=ftp.Store(path.c_str(),data.data(),data.size());
    double up=Now()-started;
    std::vector<unsigned char> back;
    started=Now();
    bool got=sent && ftp.Retrieve(path.c_str(),back,data.size()+1) && back.size()==data.size();
    double down=Now()-started;
    std::string error=sent && got ? std::string() : ftp.Error();
    ftp.Delete(path.c_str());
    ftp.Close();
    if(!sent || !got) { out.Error(502,"The test file couldn't be "+std::string(sent ? "read back" : "written")+": "+error); return; }
    double toXbox=data.size()/std::max(up,0.001), fromXbox=data.size()/std::max(down,0.001);
    XboxLog(*console,"speed test: %.1f MB/s to the Xbox, %.1f MB/s back (%d MB each way over Aurora's FTP).",toXbox/1e6,fromXbox/1e6,SpeedTestBytes>>20);
    web::Json j;
    j.Open('{').Set("address",text).Set("toXbox",toXbox).Set("fromXbox",fromXbox).Set("bytes",SpeedTestBytes).Close('}');
    out.body=j.Text();
}

// For Prometheus, Grafana or Home Assistant: /metrics (see web.cpp, which
// asks for the dashboard's password, if it has one, as HTTP Basic auth or
// the dashboard's login).
std::string Label(const std::string& text) {
    std::string out;
    for(size_t i=0;i<text.size();++i) { if(text[i]=='\\' || text[i]=='"') out+='\\'; if(text[i]!='\n') out+=text[i]; }
    return out;
}
void Metrics(web::Reply& out) {
    std::string m;
    char line[256];
    auto add=[&](const char* name, const char* help, const char* type) {
        _snprintf_s(line,sizeof(line),_TRUNCATE,"# HELP %s %s\n# TYPE %s %s\n",name,help,name,type); m+=line;
    };
    add("netdisc_info","NetDisc360's version.","gauge");
    m+="netdisc_info{version=\""+Label(NETDISC_VERSION)+"\"} 1\n";
    add("netdisc_uptime_seconds","Seconds since the server started.","gauge");
    _snprintf_s(line,sizeof(line),_TRUNCATE,"netdisc_uptime_seconds %.0f\n",Now()-StartedAt); m+=line;
    size_t games;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList.size(); }
    add("netdisc_games","Games served.","gauge");
    _snprintf_s(line,sizeof(line),_TRUNCATE,"netdisc_games %u\n",unsigned(games)); m+=line;
    add("netdisc_game_starts_total","Games started (mounted by a console) since the server started.","counter");
    _snprintf_s(line,sizeof(line),_TRUNCATE,"netdisc_game_starts_total %lld\n",GameStarts.load()); m+=line;
    std::vector<Console*> consoles=AllConsoles();
    std::string up,connections,sent,rate,playing,ping;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        long long last=RateSecond;
        for(size_t i=0;i<consoles.size();++i) {
            const Console& c=*consoles[i];
            std::string label=std::string("{console=\"")+c.text+"\"} ";
            up+="netdisc_console_up"+label+(c.answers && !c.offline ? "1\n" : "0\n");
            _snprintf_s(line,sizeof(line),_TRUNCATE,"%d\n",c.connections.load()); connections+="netdisc_console_connections"+label+line;
            _snprintf_s(line,sizeof(line),_TRUNCATE,"%llu\n",(unsigned long long)c.sent.load()); sent+="netdisc_console_sent_bytes_total"+label+line;
            _snprintf_s(line,sizeof(line),_TRUNCATE,"%.0f\n",c.RateAt(last)); rate+="netdisc_console_rate_bytes_per_second"+label+line;
            playing+="netdisc_console_playing"+label+(c.connections>0 && !c.mounted.empty() && !c.inAurora ? "1\n" : "0\n");
            if(c.answers && !c.offline) { _snprintf_s(line,sizeof(line),_TRUNCATE,"%d\n",c.pingMs.load()); ping+="netdisc_console_ping_ms"+label+line; }
        }
    }
    add("netdisc_console_up","Whether the console answers pings.","gauge"); m+=up;
    add("netdisc_console_connections","The console's NetISO connections.","gauge"); m+=connections;
    add("netdisc_console_sent_bytes_total","Game data sent to the console since the server started.","counter"); m+=sent;
    add("netdisc_console_rate_bytes_per_second","Game data sent to the console in the last second.","gauge"); m+=rate;
    add("netdisc_console_playing","Whether the console is playing a game from the server.","gauge"); m+=playing;
    add("netdisc_console_ping_ms","The console's latest ping time.","gauge"); m+=ping;
    out.type="text/plain; version=0.0.4; charset=utf-8";
    out.body=m;
}

// A whole number from low to high; false if it isn't there, and error if it isn't one.
bool Whole(const web::Value& v, const char* key, int low, int high, int& out, std::string& error) {
    const web::Value* f=v.Get(key);
    if(!f) return false;
    if(f->type!=web::Value::Number || f->number!=double(int(f->number)) || f->number<low || f->number>high) {
        error=std::string(key)+" is a whole number from "+Number(low)+" to "+Number(high)+".";
        return false;
    }
    out=int(f->number);
    return true;
}

std::string FtpFolder(std::string path) {
    while(path.size()>1 && path[path.size()-1]=='/') path.erase(path.size()-1);
    return path;
}

void UpdateConsoles(const std::vector<DWORD>& xboxes) {
    for(size_t i=0;i<xboxes.size();++i) ConsoleAt(xboxes[i]);
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t i=0;i<Consoles.size();++i) Consoles[i]->push=FromXbox(Consoles[i]->address);
}

void StartWeb(const Options& o, bool announce);

bool ChangeSettings(const web::Value& v, std::string& error) {
    if(v.type!=web::Value::Object) { error="Send the settings as a JSON object."; return false; }
    Options was=Current(), next=was;
    std::vector<std::string> changed;
    const web::Value* list;
    if((list=v.Get("folders"))) {
        if(list->type!=web::Value::Array) { error="folders is a list."; return false; }
        next.folders.clear();
        for(size_t i=0;i<list->items.size();++i) {
            if(list->items[i].type!=web::Value::String) { error="folders is a list of paths."; return false; }
            std::string folder=CleanFolder(config::FromUtf8(list->items[i].text));
            if(folder.empty()) continue;
            bool listed=false;
            for(size_t k=0;k<next.folders.size() && !listed;++k) listed=SameFolder(next.folders[k],folder);
            if(listed) continue;
            // Only a newly added folder has to open now. One already in the list stays even while its
            // drive is away, so removing or adding another folder never fails because of it.
            bool kept=false;
            for(size_t k=0;k<was.folders.size() && !kept;++k) kept=SameFolder(was.folders[k],folder);
            if(!kept && !config::IsFolder(folder)) { error=list->items[i].text+" isn't a folder this computer can open."; return false; }
            next.folders.push_back(folder);
        }
    }
    std::string text;
    if(Text(v,"xboxes",text)) {
        std::vector<DWORD> xboxes; std::string bad;
        if(!ReadAddresses(text,xboxes,bad)) { error="\""+bad+"\" isn't an IPv4 address like 192.168.1.20."; return false; }
        next.xboxes=xboxes;
    }
    // Each goes into an FTP command (or Aurora's web login), which a line break would end early.
    const char* ftpFields[]={"ftpUser","ftpPassword","xboxFolder","aurora","auroraWebUser","auroraWebPassword"};
    for(int i=0;i<6;++i)
        if(Text(v,ftpFields[i],text) && std::find_if(text.begin(),text.end(),[](char c) { return (unsigned char)c<' '; })!=text.end()) {
            error="That can't have a line break or tab in it."; return false;
        }
    if(Text(v,"ftpUser",text)) {
        if(text.empty()) { error="Aurora's FTP user name can't be empty."; return false; }
        next.ftpUser=text;
    }
    Text(v,"ftpPassword",next.ftpPassword);
    if(Text(v,"xboxFolder",text)) {
        if(text.empty() || text[0]!='/') { error="The game folder on the Xbox is an FTP path like /Hdd1/NetDisc360/Games."; return false; }
        next.xboxFolder=FtpFolder(text);
    }
    if(Text(v,"aurora",text)) {
        if(text.empty() || text[0]!='/') { error="Aurora's folder is an FTP path like /Hdd1/Apps/Aurora."; return false; }
        next.aurora=FtpFolder(text);
    }
    if(Bool(v,"push",next.push) && next.push && !CanPush) { error="This build has no launcher built in, so it can't add games to the Xbox."; return false; }
    Bool(v,"category",next.filter);
    Bool(v,"scan",next.scan);
    Bool(v,"setupDone",next.setupDone);
    Bool(v,"wizardDone",next.wizardDone);
    Whole(v,"backupEvery",0,365,next.backupEvery,error);
    Whole(v,"backupKeep",1,100,next.backupKeep,error);
    Whole(v,"saveKeep",1,100,next.saveKeep,error);
    if(!error.empty()) return false;
    Bool(v,"wake",next.wake);
    Bool(v,"saveBackup",next.saveBackup);
    Bool(v,"tuAuto",next.tuAuto);
    Bool(v,"tuAhead",next.tuAhead);
    Bool(v,"tuPush",next.tuPush);
    if(!Whole(v,"tuAutoHour",0,23,next.tuAutoHour,error) && !error.empty()) return false;
    if(Text(v,"tuFolder",text)) {
        text=Trim(text);
        while(text.size()>3 && (text[text.size()-1]=='/' || text[text.size()-1]=='\\')) text.erase(text.size()-1);
        if(text.empty()) { error="Choose a folder on this computer for the title updates."; return false; }
        if(text!=was.tuFolder) {
            // It has to be a folder this server can write in: a note goes in it that says what it's for.
            config::MakeFolder(text);
            if(!config::IsFolder(config::FromUtf8(text))) { error="NetDisc360 can't make or open "+text+". Pick a folder on a drive that's connected."; return false; }
            if(!config::WriteFile(text+"/About this folder.txt","NetDisc360 keeps the title updates it downloads from XboxUnity here,\r\nwith XboxUnity's list for each game and what each console had when it was last checked.\r\nChange the folder in the dashboard: Settings, Title updates.\r\n",false)) {
                error="NetDisc360 can't write in "+text+". Pick a folder your Windows user may change."; return false;
            }
        }
        next.tuFolder=text;
    }
    Bool(v,"saveFollow",next.saveFollow);
    if(Text(v,"wakeMac",text)) {
        next.wakeMac=wake::CleanMac(text);
        if(next.wakeMac.empty() && !Trim(text).empty()) { error="\""+text+"\" isn't a MAC address like AA:BB:CC:DD:EE:FF."; return false; }
    }
    Whole(v,"auroraWebPort",1,65535,next.auroraWebPort,error);
    if(!error.empty()) return false;
    Bool(v,"skipInstalled",next.skipInstalled);
    if(Text(v,"tileMode",text)) {
        if(!IsTileMode(text)) { error="Games come to a console as folder, god or none."; return false; }
        next.tileMode=text;
    }
    if(Text(v,"installedFolders",text)) {
        std::vector<std::string> folders=InstalledFolders(text);
        std::string list;
        for(size_t i=0;i<folders.size();++i) list+=(i ? ";" : "")+folders[i];
        if(!text.empty() && folders.empty()) { error="The folders with installed games are FTP paths like /Hdd1/Games, with semicolons between."; return false; }
        next.installedFolders=list;
    }
    Bool(v,"auroraScripts",next.auroraScripts);
    Bool(v,"restartAurora",next.restartAurora);
    if(Text(v,"auroraWebUser",text)) {
        if(text.empty()) { error="Aurora's web server user name can't be empty."; return false; }
        next.auroraWebUser=text;
    }
    Text(v,"auroraWebPassword",next.auroraWebPassword);
    Bool(v,"followAddress",next.followAddress);
    Bool(v,"keepAwake",next.keepAwake);
    Bool(v,"showName",next.showName);
    Bool(v,"tidyAurora",next.tidyAurora);
    if(Text(v,"pluginSet",text)) {
        std::vector<std::string> set=PluginSetNames(text);
        if(set.size()>5) { error="DashLaunch loads 5 plugins at most."; return false; }
        std::string list;
        for(size_t i=0;i<set.size();++i) list+=(i ? ", " : "")+set[i];
        next.pluginSet=list;
    }
    if(Text(v,"pluginKit",text)) {
        if(!text.empty() && !config::IsFolder(config::FromUtf8(text))) { error="That folder with the plugin files isn't there: "+text; return false; }
        next.pluginKit=text;
    }
    if(!Whole(v,"autoOffMinutes",0,1440,next.autoOffMinutes,error) && !error.empty()) return false;
    Bool(v,"updateCheck",next.updateCheck);
    if(Bool(v,"updateAuto",next.updateAuto) && next.updateAuto && strcmp(UpdateHow(),"app")) {
        error=InDocker ? "The Docker image is updated by pulling the new one, not by itself." : "Only NetDisc360.exe in the notification area installs updates by itself.";
        return false;
    }
    Bool(v,"updatePrerelease",next.updatePrerelease);
    if(Bool(v,"webLan",next.webLan) && next.webLan && !was.webLan && web::PasswordHash().empty()) {
        error="Set a password for the dashboard first, so only you can change it from another device.";
        return false;
    }
#ifdef _WIN32
    bool boot;
    if(InTray && Bool(v,"startWithWindows",boot) && boot!=StartsWithWindows()) {
        SetStartWithWindows(boot);
        changed.push_back(boot ? "starts with Windows" : "doesn't start with Windows");
    }
#endif
    bool folders=next.folders.size()!=was.folders.size();
    for(size_t i=0;i<next.folders.size() && !folders;++i) folders=next.folders[i]!=was.folders[i];
    if(folders) { FoldersChangedAt=(long long)(Now()*1000); ScanSoon=true; }
    if(folders) changed.push_back("game folders: "+(next.folders.empty() ? std::string("none") : Count(int(next.folders.size()),"folder","folders")));
    if(next.xboxes!=was.xboxes) changed.push_back("consoles to update: "+(next.xboxes.empty() ? std::string("every console that connects") : AddressList(next.xboxes)));
    bool login=next.ftpUser!=was.ftpUser || next.ftpPassword!=was.ftpPassword;
    if(login) changed.push_back("Aurora's FTP login");
    if(next.xboxFolder!=was.xboxFolder) changed.push_back("game folder on the Xbox: "+next.xboxFolder);
    if(next.aurora!=was.aurora) changed.push_back("Aurora's folder: "+next.aurora);
    if(next.push!=was.push) changed.push_back(next.push ? "adding games to the consoles on" : "adding games to the consoles off");
    if(next.filter!=was.filter) changed.push_back(next.filter ? "Xbox 360 category on" : "Xbox 360 category off");
    if(next.scan!=was.scan) changed.push_back(next.scan ? "Aurora scan on" : "Aurora scan off");
    if(next.webLan!=was.webLan) changed.push_back(next.webLan ? "dashboard open to other devices" : "dashboard on this computer only");
    if(next.backupEvery!=was.backupEvery)
        changed.push_back(next.backupEvery ? "settings backed up every "+Count(next.backupEvery,"day","days") : "settings backed up only by hand");
    if(next.backupKeep!=was.backupKeep) changed.push_back("keeping the newest "+Count(next.backupKeep,"automatic backup","automatic backups"));
    if(next.updateCheck!=was.updateCheck) changed.push_back(next.updateCheck ? "looking for updates" : "not looking for updates");
    if(next.updateAuto!=was.updateAuto) changed.push_back(next.updateAuto ? "updates install by themselves" : "updates install when you say");
    if(next.updatePrerelease!=was.updatePrerelease) changed.push_back(next.updatePrerelease ? "test versions count as updates" : "only full releases count as updates");
    if(next.wake!=was.wake) changed.push_back(next.wake ? "the Xbox can wake this computer" : "the Xbox doesn't wake this computer");
    if(next.wakeMac!=was.wakeMac) changed.push_back(next.wakeMac.empty() ? "waking this computer's own network adapter" : "waking "+next.wakeMac);
    if(next.saveBackup!=was.saveBackup) changed.push_back(next.saveBackup ? "game saves backed up after each game" : "game saves not backed up");
    if(next.tuAuto!=was.tuAuto) changed.push_back(next.tuAuto ? "newer title updates looked for by themselves" : "title updates looked for only when you ask");
    if(next.tuFolder!=was.tuFolder) changed.push_back("title updates kept in "+next.tuFolder);
    if(next.tuAutoHour!=was.tuAutoHour) changed.push_back("title updates looked for from "+Number(next.tuAutoHour)+":00");
    if(next.tuAhead!=was.tuAhead) changed.push_back(next.tuAhead ? "new title updates downloaded ahead of time" : "title updates downloaded when they're put on a console");
    if(next.tuPush!=was.tuPush) changed.push_back(next.tuPush ? "consoles get newer title updates by themselves" : "consoles get title updates when you say");
    if(next.saveFollow!=was.saveFollow) changed.push_back(next.saveFollow ? "saves follow the profile to each console" : "saves stay on their console");
    if(next.saveKeep!=was.saveKeep) changed.push_back("keeping the newest "+Count(next.saveKeep,"save backup","save backups")+" of each game");
    if(next.skipInstalled!=was.skipInstalled) changed.push_back(next.skipInstalled ? "games installed on a console get no tile" : "installed games get a tile too");
    if(next.tileMode!=was.tileMode) changed.push_back("new consoles get the games "+std::string(next.tileMode==TileGod ? "as Games on Demand" : next.tileMode==TileNone ? "not at all" : "as folders in "+next.xboxFolder));
    if(next.installedFolders!=was.installedFolders) changed.push_back("installed games looked for in "+(next.installedFolders.empty() ? std::string("Games on Demand only") : next.installedFolders));
    if(next.auroraScripts!=was.auroraScripts) changed.push_back(next.auroraScripts ? "Aurora scripts on" : "Aurora scripts off");
    if(next.restartAurora!=was.restartAurora) changed.push_back(next.restartAurora ? "Aurora restarted when the PC games appear or go" : "Aurora never restarted");
    if(next.auroraWebUser!=was.auroraWebUser || next.auroraWebPassword!=was.auroraWebPassword || next.auroraWebPort!=was.auroraWebPort) changed.push_back("Aurora's web server login");
    if(next.followAddress!=was.followAddress) changed.push_back(next.followAddress ? "NetISO follows this PC's address" : "NetISO.xex.txt left alone");
    if(next.keepAwake!=was.keepAwake) changed.push_back(next.keepAwake ? "PC kept awake while a console plays" : "PC may sleep while a console plays");
    if(next.pluginSet!=was.pluginSet) changed.push_back("plugin set "+next.pluginSet);
    if(next.pluginKit!=was.pluginKit) changed.push_back(next.pluginKit.empty() ? std::string("no folder with plugin files") : "plugin files from "+next.pluginKit);
    if(next.tidyAurora!=was.tidyAurora) changed.push_back(next.tidyAurora ? "Aurora's list tidied as it starts" : "Aurora's list not tidied as it starts");
    if(next.showName!=was.showName) changed.push_back(next.showName ? "each console's name shown on it when Aurora starts" : "consoles' names not shown on them");
    if(next.autoOffMinutes!=was.autoOffMinutes)
        changed.push_back(next.autoOffMinutes ? "consoles turned off "+Count(next.autoOffMinutes,"minute","minutes")+" after their last game" : "consoles not turned off after their last game");
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        Settings.folders=next.folders; Settings.xboxes=next.xboxes; Settings.ftpUser=next.ftpUser; Settings.ftpPassword=next.ftpPassword;
        Settings.xboxFolder=next.xboxFolder; Settings.aurora=next.aurora; Settings.push=next.push; Settings.filter=next.filter;
        Settings.scan=next.scan; Settings.setupDone=next.setupDone; Settings.wizardDone=next.wizardDone; Settings.webLan=next.webLan;
        Settings.backupEvery=next.backupEvery; Settings.backupKeep=next.backupKeep;
        Settings.updateCheck=next.updateCheck; Settings.updateAuto=next.updateAuto; Settings.updatePrerelease=next.updatePrerelease;
        Settings.wake=next.wake; Settings.wakeMac=next.wakeMac; Settings.saveBackup=next.saveBackup; Settings.saveKeep=next.saveKeep; Settings.saveFollow=next.saveFollow;
        Settings.tuAuto=next.tuAuto; Settings.tuFolder=next.tuFolder; Settings.tuAutoHour=next.tuAutoHour; Settings.tuAhead=next.tuAhead; Settings.tuPush=next.tuPush;
        Settings.skipInstalled=next.skipInstalled; Settings.installedFolders=next.installedFolders; Settings.auroraScripts=next.auroraScripts;
        Settings.restartAurora=next.restartAurora; Settings.auroraWebUser=next.auroraWebUser; Settings.auroraWebPassword=next.auroraWebPassword;
        Settings.auroraWebPort=next.auroraWebPort; Settings.followAddress=next.followAddress; Settings.keepAwake=next.keepAwake;
        Settings.autoOffMinutes=next.autoOffMinutes; Settings.showName=next.showName; Settings.tidyAurora=next.tidyAurora;
        Settings.pluginSet=next.pluginSet; Settings.pluginKit=next.pluginKit; Settings.tileMode=next.tileMode;
    }
    // Pre-releases in or out changes which release is the newest.
    if(next.updatePrerelease!=was.updatePrerelease || (next.updateCheck && !was.updateCheck)) CheckSoon=true;
    if(next.xboxes!=was.xboxes) UpdateConsoles(next.xboxes);
    // Anything the push depends on writes every console's folders again (only what differs).
    if(next.xboxes!=was.xboxes || login || next.xboxFolder!=was.xboxFolder || next.aurora!=was.aurora ||
       (next.push && !was.push) || (next.filter && !was.filter) || next.skipInstalled!=was.skipInstalled ||
       next.installedFolders!=was.installedFolders || (next.auroraScripts && !was.auroraScripts) || next.tidyAurora!=was.tidyAurora ||
       next.wake!=was.wake || next.wakeMac!=was.wakeMac || next.tileMode!=was.tileMode) ++PushGeneration;
    if(next.webLan!=was.webLan) StartWeb(Current(),true);
    if(next.tuFolder!=was.tuFolder) TuFolderChanged(was.tuFolder,next.tuFolder);
    // Saves follow the profile again: every console is checked anew.
    if((next.saveFollow && !was.saveFollow) || (next.saveBackup && !was.saveBackup)) {
        ForgetFollowed(next);
        FollowAllSoon();
    }
    if(!changed.empty()) {
        std::string what;
        for(size_t i=0;i<changed.size();++i) what+=(i ? "; " : "")+changed[i];
        Log("Settings changed on the dashboard: %s.",what.c_str());
        Event(EventInfo,"Settings changed: %s",what.c_str());
    }
    Save();
    return true;
}

// The copy of a game to play, chosen on the dashboard: served from the next
// look at the folders (within a second), and kept in the settings file.
bool ChooseCopy(const web::Value& v, std::string& error) {
    std::string key,path;
    if(!Text(v,"key",key) || !Text(v,"path",path)) { error="Send the game's key and the path of the copy to play."; return false; }
    path=config::FromUtf8(path);
    std::string name,kind;
    {
        std::lock_guard<std::mutex> hold(DuplicatesLock);
        Conflict* c=NULL;
        for(size_t i=0;i<Conflicts.size() && !c;++i) if(Conflicts[i].key==key) c=&Conflicts[i];
        if(!c) { error="That game isn't in your folders more than once any more."; return false; }
        const IsoFile* copy=NULL;
        for(size_t i=0;i<c->copies.size() && !copy;++i) if(c->copies[i].path==path) copy=&c->copies[i];
        if(!copy) { error="That copy isn't in your folders any more."; return false; }
        Choice choice;
        choice.path=path;
        for(size_t i=0;i<c->copies.size();++i) choice.copies.insert(CopyId(c->copies[i].path));
        Choices[key]=choice;
        name=c->name; kind=copy->kind==DiscIso ? "ISO" : copy->kind==DiscCso ? "compressed" : copy->kind==DiscGod ? "Games on Demand" : "extracted";
        // Shown as chosen right away; the served copy changes at the next look at the folders, now.
        c->chosen=true; c->open=false;
        ScanSoon=true;
        std::lock_guard<std::mutex> games(GamesListLock);
        ++GamesVersion;
    }
    Log("%s: the copy at %s is played from now on (chosen on the dashboard).",name.c_str(),path.c_str());
    Event(EventInfo,"%s: playing the %s copy from now on",name.c_str(),kind.c_str());
    Save();
    return true;
}

// Sync between computers -------------------------------------------------------
//
// With a key (Settings, Sync between computers), the save backups (Saves\),
// the profile backups (Backups\Profiles\) and the play history go to the
// sync Worker on Cloudflare and come back on every other computer connected
// to it (see sync.h): when NetDisc360 starts, every 5 minutes, after each
// save backup and when asked. Each computer keeps its own settings.

const double SyncEvery = 300;
std::atomic<bool> SyncAsked(true);
struct SyncState {
    bool running;
    long long last, lastOk;  // time() of the last pass, and of the last one without a failure.
    int sent, got, failed;   // In the last pass.
    std::string error;       // Its first failure.
    std::vector<cloudsync::Device> devices;
    std::map<std::string,std::string> sentDocs;  // SHA-256 of each document last sent (plays.ini, users.ini).
    long long stored;        // Bytes kept in the cloud, as of the last pass that listed everything.
    SyncState() : running(false), last(0), lastOk(0), sent(0), got(0), failed(0), stored(0) {}
};
std::mutex SyncStateLock;
SyncState SyncNow;  // Under SyncStateLock.

void SyncSoon() { SyncAsked=true; }

std::string CloudFolder(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"Sync"; }

// The other devices' play history, from Sync\devices\<id>\plays.ini.
void LoadOtherPlays(const Options& o) {
    std::map<std::string,Played> all;
    std::string devices=InFolder(CloudFolder(o),"devices");
    std::vector<config::Entry> ids=o.syncKey.empty() ? std::vector<config::Entry>() : config::Folders(devices);
    for(size_t i=0;i<ids.size();++i) {
        std::string text;
        std::map<std::string,Played> one;
        if(ids[i].name==o.syncId || !config::ReadFile(InFolder(InFolder(devices,ids[i].name),"plays.ini"),text,16<<20)) continue;
        ReadPlays(text,one);
        for(std::map<std::string,Played>::const_iterator p=one.begin();p!=one.end();++p) {
            Played& sum=all[p->first];
            sum.times+=p->second.times; sum.seconds+=p->second.seconds; sum.last=std::max(sum.last,p->second.last);
        }
    }
    {
        std::lock_guard<std::mutex> hold(PlaysLock);
        OtherPlays.swap(all);
    }
    std::lock_guard<std::mutex> hold(GamesListLock);
    ++GamesVersion;
}

// The users of the other computers (Sync\devices\<id>\users.ini, see
// users.h on the party branch) merged into this one's users.ini: the same
// XUID is the same user, the line changed last wins, removals carry over.
// A merge that changed users.ini sends it up on the next pass.
void MergeOtherUsers(const Options& o) {
    std::string devices=InFolder(CloudFolder(o),"devices");
    std::vector<config::Entry> ids=config::Folders(devices);
    for(size_t i=0;i<ids.size();++i) {
        std::string text, error;
        if(ids[i].name==o.syncId || !config::ReadFile(InFolder(InFolder(devices,ids[i].name),"users.ini"),text,16<<20)) continue;
        if(!MergeUsersFile(text,error)) Log("Sync: couldn't take in the users of another computer: %s",config::FromUtf8(error).c_str());
    }
    SyncSoon();  // Sends this computer's users.ini if the merge changed it.
}

void SyncPass(const Options& o) {
    const std::string folder=CloudFolder(o), url=o.syncUrl, key=o.syncKey;
    config::MakeFolder(folder);
    { std::lock_guard<std::mutex> hold(SyncStateLock); SyncNow.running=true; }
    cloudsync::Report report;
    std::string base=config::FolderOf(o.configPath);
    cloudsync::Kind saves={"saves",base+"Saves",0};
    cloudsync::Kind profiles={"profiles",InFolder(base+"Backups","Profiles"),1};
    cloudsync::Files(url,key,saves,InFolder(folder,"saves.seen"),report);
    int savesGot=report.got;
    cloudsync::Files(url,key,profiles,InFolder(folder,"profiles.seen"),report);
    // The play history and the users: this computer's own go up, the
    // others' come down (to Sync\devices\<id>\).
    std::map<std::string,std::string> sent;
    std::string error;
    { std::lock_guard<std::mutex> hold(SyncStateLock); sent=SyncNow.sentDocs; }
    const std::string devicesFolder=InFolder(folder,"devices");
    const std::string map=DiscMapPath(o.configPath), configFolder=map.substr(0,map.size()-9);
    const char* const docs[]={"plays.ini","users.ini"};
    for(size_t d=0;d<sizeof(docs)/sizeof(docs[0]);++d) {
        std::string text;
        if(config::ReadFile(configFolder+docs[d],text,16<<20) && !cloudsync::PutState(url,key,o.syncId,docs[d],text,sent[docs[d]],error)) {
            ++report.failed; report.notes.push_back(error);
        }
        int before=report.got;
        cloudsync::GetStates(url,key,o.syncId,docs[d],devicesFolder,report);
        if(report.got==before) continue;
        if(d==0) LoadOtherPlays(o);
        else MergeOtherUsers(o);
    }
    if(savesGot) FollowAllSoon();
    std::vector<cloudsync::Device> devices;
    bool listed=cloudsync::Devices(url,key,devices,error);
    if(!listed) { ++report.failed; report.notes.push_back(error); }
    {
        std::lock_guard<std::mutex> hold(SyncStateLock);
        SyncNow.running=false;
        SyncNow.last=(long long)time(NULL);
        if(!report.failed) SyncNow.lastOk=SyncNow.last;
        SyncNow.sent=report.sent; SyncNow.got=report.got; SyncNow.failed=report.failed;
        SyncNow.error=report.notes.empty() ? std::string() : report.notes[0];
        SyncNow.sentDocs=sent;
        if(listed) SyncNow.devices=devices;
        if(!report.failed || report.stored>SyncNow.stored) SyncNow.stored=report.stored;
    }
    if(report.sent || report.got) Log("Sync: sent %d and fetched %d backup(s) and play histories%s.",report.sent,report.got,
                                      savesGot ? " (new save backups from your other computers are under Saves)" : "");
    for(size_t i=0;i<report.notes.size() && i<5;++i) Log("Sync: %s",config::FromUtf8(report.notes[i]).c_str());
    for(size_t i=0;i<report.left.size();++i) Log("Sync: %s",config::FromUtf8(report.left[i]).c_str());
}

void SyncLoop() {
    double next=0;
    for(;;) {
        Sleep(1000);
        if(!SyncAsked && Now()<next) continue;
        SyncAsked=false;
        next=Now()+SyncEvery;
        Options o=Current();
        tasks::Every("sync","Sync with your other computers",SyncEvery);
        bool on=!(o.syncKey.empty() || o.syncUrl.empty() || o.syncId.empty() || o.configPath.empty());
        tasks::Off("sync",on ? "" : "Not set up (Settings, Sync between computers)");
        if(!on) continue;
        tasks::Run task("sync","Sync with your other computers");
        SyncPass(o);
        bool ok; std::string error;
        { std::lock_guard<std::mutex> hold(SyncStateLock); ok=SyncNow.last && SyncNow.lastOk==SyncNow.last; error=SyncNow.error; }
        if(!ok) task.Fail(error);
        tasks::Ran("sync",ok,error);
    }
}

std::string ComputerName() {
    char name[256]={0};
    if(gethostname(name,sizeof(name)-1) || !name[0]) return "NetDisc360";
    return config::ToUtf8(name);
}

void SyncJson(web::Json& j, const Options& o) {
    std::lock_guard<std::mutex> hold(SyncStateLock);
    j.Key("sync").Open('{');
    j.Set("on",!o.syncKey.empty()).Set("url",o.syncUrl).Set("id",o.syncId).Set("name",o.syncName).Set("computer",ComputerName());
    j.Set("saved",!o.configPath.empty()).Set("running",SyncNow.running).Set("last",SyncNow.last).Set("lastOk",SyncNow.lastOk);
    j.Set("sent",SyncNow.sent).Set("got",SyncNow.got).Set("failed",SyncNow.failed).Set("error",SyncNow.error).Set("stored",SyncNow.stored);
    j.Key("devices").Open('[');
    for(size_t i=0;i<SyncNow.devices.size();++i)
        j.Open('{').Set("id",SyncNow.devices[i].id).Set("name",SyncNow.devices[i].name).Set("added",SyncNow.devices[i].added)
         .Set("self",SyncNow.devices[i].id==o.syncId).Close('}');
    j.Close(']').Close('}');
}

// The dashboard's Sync between computers: connect (url, key: the owner key
// or another computer's, name), off, now, remove (id).
void SyncApi(const std::string& what, const web::Value& v, web::Reply& out) {
    Options o=Current();
    std::string error;
    if(what=="connect") {
        std::string url, key, name;
        Text(v,"url",url); Text(v,"key",key); Text(v,"name",name);
        url=cloudsync::Base(url); key=Trim(key); name=Trim(name);
        if(name.empty()) name=ComputerName();
        if(o.configPath.empty()) { out.Error(400,"The settings aren't kept in a file (start NetDisc360 with --config), so there's nowhere to sync to."); return; }
        if(key.empty()) { out.Error(400,"Paste the sync's key: the owner key, or a key from another computer's NetDisc360."); return; }
        std::string id, deviceKey;
        if(!cloudsync::Connect(url,key,name,id,deviceKey,error)) { out.Error(400,error); return; }
        {
            std::lock_guard<std::mutex> hold(SettingsLock);
            Settings.syncUrl=url; Settings.syncKey=deviceKey; Settings.syncId=id; Settings.syncName=name;
        }
        { std::lock_guard<std::mutex> hold(SyncStateLock); SyncNow=SyncState(); }
        Save();
        Log("Sync: this computer is connected to %s as \"%s\".",url.c_str(),config::FromUtf8(name).c_str());
        Event(EventGood,"Sync between computers is on");
        SyncSoon();
    } else if(what=="off") {
        {
            std::lock_guard<std::mutex> hold(SettingsLock);
            Settings.syncKey.clear(); Settings.syncId.clear();
        }
        { std::lock_guard<std::mutex> hold(SyncStateLock); SyncNow=SyncState(); }
        { std::lock_guard<std::mutex> hold(PlaysLock); OtherPlays.clear(); }
        { std::lock_guard<std::mutex> hold(GamesListLock); ++GamesVersion; }
        Save();
        Log("Sync: turned off on this computer (its backups stay here and in the cloud).");
    } else if(what=="now") {
        if(o.syncKey.empty()) { out.Error(400,"Sync isn't on."); return; }
        SyncSoon();
    } else if(what=="remove") {
        std::string id;
        Text(v,"id",id);
        if(o.syncKey.empty()) { out.Error(400,"Sync isn't on."); return; }
        if(!cloudsync::Remove(o.syncUrl,o.syncKey,id,error)) { out.Error(400,error); return; }
        Log("Sync: a computer's key was taken away (%s).",id.c_str());
        SyncSoon();
    } else { out.Error(404,"Not here."); return; }
    web::Json j;
    j.Open('{').Set("ok",true);
    SyncJson(j,Current());
    j.Close('}');
    out.body=j.Text();
}

// Anonymous usage statistics (stats.h) -------------------------------------------

// Seconds after the start before the first report (--stats-delay for the
// tests), then one a day; one that failed is tried again an hour later.
double StatsDelay = 600;
const double StatsEvery = 86400, StatsRetry = 3600;
std::mutex StatsStateLock;
struct StatsState {
    long long last, lastOk;  // Unix times of the last report tried and the last one that went.
    std::string error;       // Why the last one didn't go ("" if it did).
    std::string everyone;    // Everyone's totals, as the Worker gave them, and when (Now()).
    double everyoneAt;
    StatsState() : last(0), lastOk(0), everyoneAt(-1e9) {}
} StatsNow;
std::atomic<bool> StatsAsked(false);

// Prefer current evidence at an address. A saved console may not have
// reconnected since startup, and a new one may not have been saved yet.
long long StatsConsoleCount() {
    consoleid::Endpoints endpoints;
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        for(const auto& c:Known) endpoints[c.address]=c.identity;
    }
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<Consoles.size();++i) {
            const Console& c=*Consoles[i];
            if(c.Forgotten()) endpoints.erase(c.text);
            else endpoints[c.text]=c.identity;
        }
    }
    return consoleid::Count(endpoints);
}

// The report as it would be sent now (with the install id o has, or a
// stand-in for the preview before there is one).
std::string StatsReport(const Options& o) {
    stats::Facts f;
    f.install=o.statsId.empty() ? std::string(32,'0') : o.statsId;
    f.version=NETDISC_VERSION;
    f.system=stats::System(InDocker);
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        f.games=(long long)GamesList.size();
        for(size_t i=0;i<GamesList.size();++i) {
            const IsoFile& g=GamesList[i];
            if(g.xbe) ++f.xbox1;
            if(g.kind==DiscIso) ++f.iso; else if(g.kind==DiscCso) ++f.compressed; else if(g.kind==DiscGod) ++f.god; else ++f.extracted;
        }
    }
    f.consoles=StatsConsoleCount();
    {
        double seconds=0;
        std::lock_guard<std::mutex> hold(PlaysLock);
        for(std::map<std::string,Played>::const_iterator p=Plays.begin();p!=Plays.end();++p) seconds+=p->second.seconds;
        f.hoursPlayed=(long long)(seconds/3600);
    }
    f.tileMode=o.tileMode;
    // Which features are on (the Worker knows exactly these names).
    const std::pair<const char*,bool> features[]={
        std::make_pair("tray",InTray), std::make_pair("password",!web::PasswordHash().empty()), std::make_pair("otherDevices",o.webLan || o.webAddress!="127.0.0.1"),
        std::make_pair("sync",!o.syncKey.empty()), std::make_pair("saveBackups",o.saveBackup), std::make_pair("savesFollow",o.saveBackup && o.saveFollow),
        std::make_pair("tuAuto",o.tuAuto), std::make_pair("updateCheck",o.updateCheck), std::make_pair("updateAuto",o.updateAuto),
        std::make_pair("auroraScripts",o.auroraScripts), std::make_pair("tidyAurora",o.tidyAurora), std::make_pair("autoOff",o.autoOffMinutes>0),
        std::make_pair("showName",o.showName), std::make_pair("skipInstalled",o.skipInstalled), std::make_pair("wake",o.wake),
    };
    for(size_t i=0;i<sizeof(features)/sizeof(features[0]);++i) if(features[i].second) f.features.push_back(features[i].first);
    return stats::Report(f);
}

void StatsLoop() {
    double next=Now()+StatsDelay;
    for(int tick=0;;++tick) {
        Sleep(1000);
        if(tick%60==0) stats::Keep();
        if(!StatsAsked && Now()<next) continue;
        StatsAsked=false;
        Options o=Current();
        if(o.statsShare!="yes" || o.statsId.empty() || o.statsUrl.empty()) { next=Now()+StatsRetry; continue; }
        stats::Keep();
        std::string error;
        bool sent=stats::Send(o.statsUrl,StatsReport(o),error);
        next=Now()+(sent ? StatsEvery : StatsRetry);
        std::lock_guard<std::mutex> hold(StatsStateLock);
        bool told=!StatsNow.error.empty();
        StatsNow.last=(long long)time(NULL);
        if(sent) StatsNow.lastOk=StatsNow.last;
        StatsNow.error=sent ? std::string() : error;
        if(!sent && !told) Log("Statistics: %s (tried again in an hour).",error.c_str());
    }
}

void StatsJson(web::Json& j, const Options& o) {
    std::string report=StatsReport(o);
    std::lock_guard<std::mutex> hold(StatsStateLock);
    j.Set("share",o.statsShare).Set("asked",!o.statsShare.empty()).Set("on",!o.statsUrl.empty()).Set("url",o.statsUrl);
    j.Key("report").Raw(report);
    j.Set("last",StatsNow.last).Set("lastOk",StatsNow.lastOk).Set("error",StatsNow.error);
    j.Key("here").Open('{').Set("streamed",stats::Streamed()).Set("gameStarts",stats::Starts()).Set("since",stats::Since()).Close('}');
}

// The dashboard's Statistics: GET /api/stats (what's sent and what's kept
// here), GET /api/stats/everyone (the Worker's totals, kept 10 minutes) and
// POST /api/stats {share: true or false}.
void StatsApi(const std::string& method, const std::string& what, const web::Value& v, web::Reply& out) {
    Options o=Current();
    if(method=="GET" && what=="everyone") {
        if(o.statsUrl.empty()) { out.Error(400,"This NetDisc360 has no statistics address."); return; }
        std::string body, error;
        {
            std::lock_guard<std::mutex> hold(StatsStateLock);
            if(Now()-StatsNow.everyoneAt<600) body=StatsNow.everyone;
        }
        if(body.empty()) {
            if(!stats::Everyone(o.statsUrl,body,error)) { out.Error(502,error); return; }
            std::lock_guard<std::mutex> hold(StatsStateLock);
            StatsNow.everyone=body; StatsNow.everyoneAt=Now();
        }
        out.body=body;
        return;
    }
    if(method=="POST" && what.empty()) {
        bool share=false;
        if(!Bool(v,"share",share)) { out.Error(400,"Send share: true or false."); return; }
        if(o.configPath.empty()) { out.Error(400,"The settings aren't kept in a file (start NetDisc360 with --config), so the choice couldn't be kept."); return; }
        std::string dropped;
        {
            std::lock_guard<std::mutex> hold(SettingsLock);
            if(share) {
                if(Settings.statsId.empty()) Settings.statsId=stats::NewInstall();
                Settings.statsShare="yes";
            } else {
                dropped=Settings.statsId;
                Settings.statsShare="no"; Settings.statsId.clear();
            }
        }
        Save();
        if(share && o.statsShare!="yes") {
            Log("Statistics: you chose to share anonymous statistics (Settings, Statistics shows what is sent).");
            StatsAsked=true;
        } else if(!share && o.statsShare!="no") {
            Log("Statistics: you chose not to share anonymous statistics; nothing is sent.");
            // What this install sent before is taken out of everyone's totals.
            if(!dropped.empty() && !o.statsUrl.empty()) {
                std::string url=o.statsUrl;
                std::thread([url,dropped]() {
                    std::string error;
                    if(!stats::Forget(url,dropped,error)) Log("Statistics: this install's numbers couldn't be removed: %s",error.c_str());
                }).detach();
            }
            std::lock_guard<std::mutex> hold(StatsStateLock);
            StatsNow.last=StatsNow.lastOk=0; StatsNow.error.clear();
        }
    } else if(!(method=="GET" && what.empty())) { out.Error(404,"Not here."); return; }
    web::Json j;
    j.Open('{').Set("ok",true);
    StatsJson(j,Current());
    j.Close('}');
    out.body=j.Text();
}

// Backups of the settings ---------------------------------------------------------

std::mutex BackupLock;

// Backups next to the settings file; "" without one.
std::string BackupFolder(const Options& o) { return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"Backups"; }

// A backup of the settings file and the disc map as they are now.
bool MakeBackup(const char* kind, std::string& name, std::string& error, const std::string& spare = std::string()) {
    Options o=Current();
    if(o.configPath.empty()) { error="The settings aren't kept in a file (start NetDisc360 with --config), so there's nothing to back up."; return false; }
    Save();
    std::map<std::string,std::string> files;
    std::string text;
    if(!config::ReadFile(o.configPath,text,1<<20)) { error="Can't read "+o.configPath+"."; return false; }
    files["netdisc.ini"]=text;
    if(config::ReadFile(DiscMapPath(o.configPath),text,1<<20)) files["discs.ini"]=text;
    std::lock_guard<std::mutex> hold(BackupLock);
    if(!backup::Make(BackupFolder(o),kind,files,name,error)) {
        Log("Couldn't back up the settings: %s",config::FromUtf8(error).c_str());
        return false;
    }
    Log("Settings backed up (%s): %s",kind,config::FromUtf8(name).c_str());
    int removed=backup::Prune(BackupFolder(o),o.backupKeep,spare);
    if(removed) Log("Deleted the %s oldest automatic backup%s, keeping the newest %d.",Number(removed).c_str(),removed==1 ? "" : "s",o.backupKeep);
    return true;
}

void Backups(web::Reply& out) {
    Options o=Current();
    std::string folder=BackupFolder(o);
    std::vector<backup::Info> list;
    if(!folder.empty()) { std::lock_guard<std::mutex> hold(BackupLock); list=backup::List(folder); }
    web::Json j;
    j.Open('{').Set("available",!folder.empty()).Set("folder",folder).Set("platform",backup::Platform()).Key("backups").Open('[');
    for(size_t i=0;i<list.size();++i) {
        const backup::Info& b=list[i];
        j.Open('{').Set("name",b.name).Set("kind",b.kind).Set("version",b.version).Set("platform",b.platform);
        j.Set("time",b.time).Set("size",b.size).Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

std::string BackupPath(const std::string& name) {
#ifdef _WIN32
    return BackupFolder(Current())+"\\"+name;
#else
    return BackupFolder(Current())+"/"+name;
#endif
}

// A backup in the folder, by its file name, as its bytes.
bool ReadBackup(const std::string& name, std::string& data, std::string& error) {
    std::string folder=BackupFolder(Current());
    if(folder.empty() || !backup::Named(name)) { error="There's no backup by that name."; return false; }
    std::lock_guard<std::mutex> hold(BackupLock);
    if(!config::ReadFile(BackupPath(name),data,8<<20)) { error="That backup isn't there any more."; return false; }
    return true;
}

// The settings from the file again, after a restore: the command line's
// options under what the file says, as at a start (the ports stay until the
// next start).
void Reload(std::vector<std::string>& notes) {
    Options was=Current(), o=CommandLine;
    o.configPath=was.configPath;
    LoadConfig(o);
    if(!CanPush) o.push=false;
    if(o.webLan && web::PasswordHash().empty()) {
        o.webLan=false;
        notes.push_back("The backup lets other devices open the dashboard but has no password, so it's on this computer only until you set one.");
    }
    if(o.webPort!=was.webPort) notes.push_back("The backup's dashboard port ("+Number(o.webPort)+") is used from the next start.");
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        Settings.folders=o.folders; Settings.xboxes=o.xboxes; Settings.ftpUser=o.ftpUser; Settings.ftpPassword=o.ftpPassword;
        Settings.xboxFolder=o.xboxFolder; Settings.aurora=o.aurora; Settings.push=o.push; Settings.filter=o.filter; Settings.scan=o.scan;
        Settings.setupDone=o.setupDone; Settings.wizardDone=o.wizardDone; Settings.toldTray=o.toldTray; Settings.webLan=o.webLan;
        Settings.backupEvery=o.backupEvery; Settings.backupKeep=o.backupKeep;
        Settings.updateCheck=o.updateCheck; Settings.updateAuto=o.updateAuto && !strcmp(UpdateHow(),"app"); Settings.updatePrerelease=o.updatePrerelease;
        Settings.skipInstalled=o.skipInstalled; Settings.installedFolders=o.installedFolders; Settings.auroraScripts=o.auroraScripts;
        Settings.restartAurora=o.restartAurora; Settings.auroraWebUser=o.auroraWebUser; Settings.auroraWebPassword=o.auroraWebPassword;
        Settings.auroraWebPort=o.auroraWebPort; Settings.followAddress=o.followAddress; Settings.keepAwake=o.keepAwake;
        Settings.autoOffMinutes=o.autoOffMinutes; Settings.showName=o.showName; Settings.tidyAurora=o.tidyAurora;
        Settings.pluginSet=o.pluginSet; Settings.pluginKit=o.pluginKit; Settings.tileMode=o.tileMode;
    }
    UpdateConsoles(o.xboxes);
    FoldersChangedAt=(long long)(Now()*1000);
    ScanSoon=true;
    ++PushGeneration;
    { std::lock_guard<std::mutex> hold(GamesListLock); ++GamesVersion; }
    if(o.webLan!=was.webLan) StartWeb(Current(),true);
    CheckSoon=true;
    Save();
}

// Puts a backup's settings (data: the backup's bytes) in place of the ones
// now, which are backed up first, and uses them at once.
// from: the backup's name when it is one in the Backups folder.
bool Restore(const std::string& data, std::vector<std::string>& notes, std::string& error, const std::string& from = std::string()) {
    std::map<std::string,std::string> files;
    backup::Info info;
    if(!backup::Open(data,files,info,error)) return false;
    Options now=Current();
    if(now.configPath.empty()) { error="The settings aren't kept in a file (start NetDisc360 with --config), so a backup can't be restored."; return false; }
    std::string undo;
    if(!MakeBackup("restore",undo,error,from)) { error="The settings now couldn't be backed up first, so nothing was restored. "+error; return false; }
    config::File f;
    f.Read(files["netdisc.ini"]);
    // Aurora's FTP password is encrypted for the Windows user that saved it;
    // where it can't be read, the one in use stays.
    std::string password;
    bool here=info.platform.empty() || info.platform==backup::Platform();
    if(f.Has("ftp_password") && (!here || !config::Unprotect(f.Get("ftp_password"),password))) {
        notes.push_back("Aurora's FTP password in the backup can only be read by the Windows user that made it, so the password you use now was kept.");
        f.Set("ftp_password",config::Protect(now.ftpPassword));
    }
    if(f.Has("aurora_web_password") && (!here || !config::Unprotect(f.Get("aurora_web_password"),password)))
        f.Set("aurora_web_password",config::Protect(now.auroraWebPassword));
    f.Remove("updated_from");
    f.Remove("update_to");
    f.Remove("update_backup");
    {   // The update history, and a version skipped since it didn't start here, are this copy's own, not the backup's.
        std::lock_guard<std::mutex> hold(SettingsLock);
        f.Set("update_history",HistoryText(UpdateHistory));
        if(UpdateSkip.empty()) f.Remove("update_skip");
        else f.Set("update_skip",UpdateSkip);
    }
    int missing=0, folders=int(Listed(f,"folders"));
    for(int i=1;i<=folders;++i) if(!config::IsFolder(config::FromUtf8(f.Get(("folder"+Number(i)).c_str())))) ++missing;
    if(missing) notes.push_back(Count(missing,"of the backup's game folders isn't","of the backup's game folders aren't")+" on this computer; change them on the Game folders page.");
    if(PasswordFixed && f.Has("web_password")) notes.push_back("The dashboard's password stays the one set with NETDISC_WEB_PASSWORD.");
    {
        std::lock_guard<std::mutex> hold(SaveLock);
        if(!config::WriteFile(now.configPath,f.Text(),true)) { error="Can't write "+now.configPath+"."; return false; }
    }
    if(files.count("discs.ini")) {
        std::lock_guard<std::mutex> hold(MapLock);
        if(!config::WriteFile(DiscMapPath(now.configPath),files["discs.ini"],false)) notes.push_back("The disc map couldn't be written, so it stays as it was.");
    }
    Reload(notes);
    char made[64]="";
    if(info.time) {
        time_t t=time_t(info.time);
        struct tm local;
#ifdef _WIN32
        bool known=!localtime_s(&local,&t);
#else
        bool known=localtime_r(&t,&local)!=NULL;
#endif
        if(known) strftime(made,sizeof(made),"%Y-%m-%d %H:%M",&local);  // A time out of range would end the program on Windows.
    }
    Log("Settings restored from a backup%s%s%s; the settings before are in %s.",*made ? " made " : "",made,
        info.version.empty() ? "" : (" by NetDisc360 "+info.version).c_str(),config::FromUtf8(undo).c_str());
    for(size_t i=0;i<notes.size();++i) Log("  %s",config::FromUtf8(notes[i]).c_str());
    Event(EventInfo,"Settings restored from a backup%s%s",*made ? " made " : "",made);
    return true;
}

// Scheduled backups: one every backupEvery days, looked for every ten
// minutes from five minutes after the start (so a first start's half-made
// settings aren't the first backup).
void BackupLoop() {
    Sleep(300000);
    for(;;) {
        Options o=Current();
        std::string folder=BackupFolder(o), name, error;
        tasks::Every("backup","Back up NetDisc360's settings",o.backupEvery*86400.0);
        tasks::Off("backup",o.backupEvery<=0 ? "Off in Settings, Backups" : folder.empty() ? "The settings aren't kept in a file" : "");
        if(o.backupEvery>0 && !folder.empty()) {
            long long newest=0;
            {
                std::lock_guard<std::mutex> hold(BackupLock);
                std::vector<backup::Info> list=backup::List(folder);
                for(size_t i=0;i<list.size();++i) if(list[i].kind=="scheduled") newest=std::max(newest,list[i].time);
            }
            if((long long)time(NULL)-newest>=o.backupEvery*86400LL-60) {
                tasks::Run task("backup","Back up NetDisc360's settings");
                bool made=MakeBackup("scheduled",name,error);
                if(!made) task.Fail(error);
                tasks::Ran("backup",made,error);
            } else if(newest) tasks::Ran("backup",true,"",newest+o.backupEvery*86400LL);
        }
        Sleep(600000);
    }
}

// Updates, continued ----------------------------------------------------------------

// GitHub's list of releases (or --releases's file, for the tests).
bool FetchReleases(const Options& o, std::string& body, std::string& error) {
    if(o.releasesFile.empty()) return update::Fetch(update::ReleasesUrl(),body,8<<20,NULL,error);
    if(config::ReadFile(o.releasesFile,body,8<<20)) return true;
    error="Can't read "+o.releasesFile+".";
    return false;
}

bool UpdateNewer() {
    std::lock_guard<std::mutex> hold(UpdateLock);
    return Updates.found && update::Compare(Updates.latest.version,NETDISC_VERSION)>0;
}

// Asks GitHub for the newest release; false with why in error.
bool CheckForUpdate(std::string& error) {
    Options o=Current();
    {
        std::lock_guard<std::mutex> hold(UpdateLock);
        if(Updates.checking) { error="It's checking already."; return false; }
        Updates.checking=true;
    }
    std::string body;
    update::Release r;
    std::vector<update::Release> releases;
    bool answered=FetchReleases(o,body,error);
    bool ok=answered && update::List(body,o.updatePrerelease,releases,error);
    if(ok) r=releases[0];
    std::string tell;
    {
        std::lock_guard<std::mutex> hold(UpdateLock);
        Updates.checking=false;
        if(answered) Updates.checkedAt=(long long)time(NULL);
        Updates.error=ok ? std::string() : error;
        Updates.found=ok;
        if(ok) { Updates.latest=r; Updates.releases.swap(releases); }
        if(ok && update::Compare(r.version,NETDISC_VERSION)>0 && Updates.told!=r.version) tell=Updates.told=r.version;
    }
    if(!ok) Log("Update check: %s",error.c_str());
    if(!tell.empty()) {
        Log("NetDisc360 %s is out (this is %s): %s",tell.c_str(),NETDISC_VERSION,r.page.c_str());
        Event(EventInfo,"NetDisc360 %s is out; see what's new under Settings, App updates",tell.c_str());
#ifdef _WIN32
        if(InTray && !o.updateAuto) Notify("NetDisc360 "+tell+" is out","Click here to see what's new and install it.","#settings/updates",false);
#endif
    }
    return ok;
}

void DownloadProgress(long long got, long long total) {
    std::lock_guard<std::mutex> hold(UpdateLock);
    Updates.got=got; Updates.total=total;
}

// Whether a console is connected (playing, or about to).
bool ConsolesBusy() {
    std::vector<Console*> consoles=AllConsoles();
    for(size_t i=0;i<consoles.size();++i) if(consoles[i]->connections>0) return true;
    return false;
}

// Downloads the newest release's NetDisc360.exe, checks it, backs up the
// settings and puts it in place of this exe, which then restarts as it. One
// installing by itself (automatic) leaves it should a console start a game.
// wanted: the version whose changes were shown, if any; should a newer one
// have come out since, nothing is installed, so its changes can be seen first.
void InstallUpdate(bool automatic, std::string wanted) {
    Options o=Current();
    std::string body, exe, error, name;
    update::Release r;
    bool ok=FetchReleases(o,body,error) && update::Newest(body,o.updatePrerelease,r,error);
    if(ok && update::Compare(r.version,NETDISC_VERSION)<=0) { ok=false; error="This is the newest version already."; }
    if(ok && !wanted.empty() && r.version!=wanted) {
        ok=false;
        error="NetDisc360 "+r.version+" came out since you looked. Check now to see its changes, then install it.";
        CheckSoon=true;
    }
    if(ok && r.exeUrl.empty()) { ok=false; error="Release "+r.tag+" has no NetDisc360.exe to install; download it from GitHub."; }
    if(ok && o.releasesFile.empty() && !update::FromRepo(r.exeUrl)) { ok=false; error="Release "+r.tag+"'s NetDisc360.exe isn't on "+NETDISC_REPO+"'s releases, so it wasn't installed."; }
    if(ok) {
        Log("Downloading NetDisc360 %s: %s",r.version.c_str(),r.exeUrl.c_str());
        ok=update::Fetch(r.exeUrl,exe,256<<20,DownloadProgress,error);
    }
    if(ok) {
        std::lock_guard<std::mutex> hold(UpdateLock);
        Updates.stage="check";
    }
    ok=ok && update::CheckExe(exe,r,error);
    // With an update key (version.h), the release's signature has to match too.
    if(ok && update::Signed()) {
        std::string signature;
        if(r.sigUrl.empty()) { ok=false; error="Release "+r.tag+" has no NetDisc360.exe.sig, so it wasn't installed."; }
        else if(o.releasesFile.empty() && !update::FromRepo(r.sigUrl)) { ok=false; error="Release "+r.tag+"'s signature isn't on "+NETDISC_REPO+"'s releases, so nothing was installed."; }
        else ok=update::Fetch(r.sigUrl,signature,4096,NULL,error) && update::CheckSignature(exe,signature,error);
    }
#ifdef _WIN32
    if(ok && automatic && ConsolesBusy()) { ok=false; error="A console started a game; it installs later."; }
#endif
    // The settings are backed up first, to go back to from the Backups page.
    if(ok) {
        std::lock_guard<std::mutex> hold(UpdateLock);
        Updates.stage="backup";
    }
    if(ok && !o.configPath.empty() && !MakeBackup("update",name,error)) {
        ok=false;
        error="The settings couldn't be backed up first, so nothing was installed. "+error;
    }
    if(ok) {
        std::lock_guard<std::mutex> hold(UpdateLock);
        Updates.stage="restart";
    }
#ifdef _WIN32
    if(ok) {
        { std::lock_guard<std::mutex> hold(SettingsLock); UpdatedFrom=NETDISC_VERSION; UpdateTo=r.version; UpdateBackup=name; }
        Save();
        Log("Installing NetDisc360 %s in place of %s; it restarts.",r.version.c_str(),NETDISC_VERSION);
        Event(EventInfo,"Installing NetDisc360 %s; it restarts in a moment",r.version.c_str());
        ok=InstallExe(exe,error);
        if(!ok) { { std::lock_guard<std::mutex> hold(SettingsLock); UpdatedFrom.clear(); UpdateTo.clear(); UpdateBackup.clear(); } Save(); }
    }
#else
    if(ok) { ok=false; error="This build doesn't install updates itself."; }
#endif
    if(ok) return;  // It's restarting.
    Log("The update wasn't installed: %s",error.c_str());
    Event(EventWarning,"The update wasn't installed: %s",error.c_str());
    std::lock_guard<std::mutex> hold(UpdateLock);
    Updates.installing=false;
    Updates.stage.clear();
    Updates.installError=error;
}

bool StartInstall(std::string& error, bool automatic=false, const std::string& wanted=std::string()) {
    if(strcmp(UpdateHow(),"app")) {
        error=InDocker ? "The Docker image is updated by pulling the new one: docker compose pull, then docker compose up -d."
                       : "This copy is updated by hand: download the new one from GitHub.";
        return false;
    }
    std::lock_guard<std::mutex> hold(UpdateLock);
    if(Updates.installing) { error="It's installing already."; return false; }
    Updates.installing=true; Updates.stage="download"; Updates.got=Updates.total=0; Updates.installError.clear();
    std::thread(InstallUpdate,automatic,wanted).detach();
    return true;
}

// Looks for an update a minute after the start, then every twelve hours (an
// hour after a check that failed). One that installs by itself waits until
// no console is playing.
void UpdateLoop() {
    double next=Now()+60;
    for(;;) {
        Sleep(5000);
        Options o=Current();
        if(!ChecksUpdates(o) || (!o.updateCheck && !CheckSoon)) continue;
        if(Now()<next && !CheckSoon) continue;
        CheckSoon=false;
        std::string error;
        tasks::Every("update","Look for a newer NetDisc360",12*3600);
        bool checked=CheckForUpdate(error);
        next=Now()+(checked ? 12*3600 : 3600);
        tasks::Ran("update",checked,error,(long long)time(NULL)+(checked ? 12*3600 : 3600));
        if(!o.updateAuto || !UpdateNewer() || strcmp(UpdateHow(),"app")) continue;
        std::string skip;
        { std::lock_guard<std::mutex> hold(SettingsLock); skip=UpdateSkip; }
        { std::lock_guard<std::mutex> hold(UpdateLock); if(!skip.empty() && Updates.latest.version==skip) continue; }
        if(ConsolesBusy()) { next=Now()+1800; continue; }
        Log("Installing the update by itself (Settings, App updates).");
        StartInstall(error,true);
    }
}

void UpdateInfo(web::Reply& out) {
    web::Json j;
    j.Open('{').Set("version",NETDISC_VERSION).Set("commit",NETDISC_COMMIT).Set("built",__DATE__ " " __TIME__);
    UpdateJson(j,Current(),true);
    j.Close('}');
    out.body=j.Text();
}

// Copying to the console: whole games, install content, title updates ----------
//
// Copy to Xbox puts a whole game on the console's hard drive, so it plays
// without the network, as a Games on Demand package (see CopyGame). A game
// whose play disc needs an install disc's content (GTA V) gets that too,
// copied from the install disc to Content, where the launcher and the game
// look for it (see CopyContent); an install disc on its own copies just its
// content.
//
// Everything that writes to a console goes in that console's queue and runs
// one after another (see CopyWorker), as Aurora's FTP server takes one
// upload at a time: two at once leave files the console can't read. A
// queue goes on while the dashboard is closed.
const char ContentRoot[] = "/Hdd1/Content";

struct ContentCopy {
    int id;
    DWORD address;
    std::string kind;                 // game, content, update, package, files, remove.
    bool whole;                       // kind game.
    std::string console, game, disc;  // The game asked for, and the disc copied (UTF-8, as listed).
    std::string label;                // What the queue calls it ("Title Update 5"); for an update its id is key.
    std::string key;                  // Tells apart two jobs of a kind for the same game (an update's id).
    std::string folder;               // game: the FTP path of the folder its package goes in.
    std::string phase;                // game: prepare (reading the disc for its hashes), then send.
    std::string state, error, current;  // state: queued, copying, done, failed or stopped; current: the file being sent.
    std::string note;                 // Something to tell about one that's done.
    U64 total, done, copied;          // copied: sent this time (files already there count in done only).
    int files, file, skipped;
    long long queuedAt, startedAt, endedAt;  // time().
    double began;                     // Now() when sending started, for the speed.
    std::atomic<bool> stop;
    bool quiet;                       // Started by the server itself (TuAutoLoop): how it ended goes in the log only.
    std::function<void(std::shared_ptr<ContentCopy>)> run;
    ContentCopy() : id(0), address(0), whole(false), total(0), done(0), copied(0), files(0), file(0), skipped(0),
                    queuedAt(0), startedAt(0), endedAt(0), began(0), stop(false), quiet(false) {}
};
std::mutex CopyLock;  // Guards the fields of each ContentCopy that change while it runs, and the lists below.
std::vector<std::shared_ptr<ContentCopy> > Copies;  // The queued, running and latest finished ones, oldest first.
std::set<DWORD> CopyWorkers;  // Consoles whose queue runs now.
int NextCopyId=1;
bool WaitForPush(DWORD address);

std::string SizeText(U64 n) {
    char text[32];
    if(n>=1000000000ULL) _snprintf_s(text,sizeof(text),_TRUNCATE,"%.1f GB",n/1e9);
    else if(n>=1000000ULL) _snprintf_s(text,sizeof(text),_TRUNCATE,"%.0f MB",n/1e6);
    else _snprintf_s(text,sizeof(text),_TRUNCATE,"%.0f KB",n/1e3);
    return text;
}

void EndCopy(ContentCopy& c, const Console* console, const char* state, const std::string& error) {
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        if(c.state!="copying" && c.state!="queued") return;  // Ended already.
        c.state=state; c.error=error; c.endedAt=(long long)time(NULL); c.current.clear();
    }
    char where[16]; AddressText(c.address,where,sizeof(where));
    std::string text;
    int kind=EventGood;
    bool done=!strcmp(state,"done"), stopped=!strcmp(state,"stopped");
    if(c.kind=="game") {
        if(done) text=c.game+" is on the hard drive ("+SizeText(c.total)+")";
        else if(stopped) { text="Stopped copying "+c.game+" to the hard drive"; kind=EventInfo; }
        else { text="Copying "+c.game+" to the hard drive stopped; the log says why"; kind=EventWarning; }
    } else if(c.kind=="update") {
        if(done) text=c.label+" for "+c.game+" is on the console"+(c.skipped ? " (it was there already)" : "");
        else if(stopped) { text="Stopped putting "+c.label+" for "+c.game+" on the console"; kind=EventInfo; }
        else { text="Putting "+c.label+" for "+c.game+" on the console stopped; the log says why"; kind=EventWarning; }
    } else if(c.kind=="package") {
        if(done) text=c.game+" is on the console";
        else if(stopped) { text="Stopped copying "+c.game; kind=EventInfo; }
        else { text="Copying "+c.game+" stopped; the log says why"; kind=EventWarning; }
    } else if(c.kind=="files") {
        if(done) text=c.game+" is on the hard drive ("+SizeText(c.total)+")";
        else if(stopped) { text="Stopped copying "+c.game+" to the hard drive"; kind=EventInfo; }
        else { text="Copying "+c.game+" to the hard drive stopped; the log says why"; kind=EventWarning; }
    } else if(c.kind=="tuoff") {
        if(done) text=c.game+" starts without a title update";
        else if(stopped) { text="Didn't turn "+c.game+"'s title updates off"; kind=EventInfo; }
        else { text="Turning "+c.game+"'s title updates off stopped; the log says why"; kind=EventWarning; }
    } else if(c.kind=="check") {
        if(stopped) { text="Didn't check its title updates"; kind=EventInfo; }
        else { text="Couldn't read its title updates; the log says why"; kind=EventWarning; }
    } else if(c.kind=="remove") {
        if(done) text=c.game+" is off the console's hard drive";
        else if(stopped) { text="Didn't remove "+c.game; kind=EventInfo; }
        else { text="Removing "+c.game+" from the console stopped; the log says why"; kind=EventWarning; }
    }
    else if(done) text=c.game+"'s content is installed ("+SizeText(c.total)+")";
    else if(stopped) { text="Stopped installing "+c.game+"'s content"; kind=EventInfo; }
    else { text="Installing "+c.game+"'s content stopped; the log says why"; kind=EventWarning; }
    Log("Xbox %s: %s%s%s",where,text.c_str(),error.empty() ? "." : ": ",error.c_str());
    if(c.quiet) return;
    if(console) XboxEvent(*console,kind,text);
    else Event(kind,"%s on %s",text.c_str(),where);
}

// What the Tasks page calls a console job (native text).
std::string CopyTaskName(const ContentCopy& c) {
    std::string game=config::FromUtf8(c.game), label=config::FromUtf8(c.label);
    if(c.kind=="game" || c.kind=="files") return "Copy "+game+" to the hard drive";
    if(c.kind=="update") return "Put "+label+" for "+game+" on the console";
    if(c.kind=="package") return "Copy "+game;
    if(c.kind=="tuoff") return "Turn "+game+"'s title updates off";
    if(c.kind=="check") return "Check its title updates";
    if(c.kind=="remove") return "Remove "+game+" from the hard drive";
    return "Install "+game+"'s content";
}

// The console a task works on, as the Tasks page names it.
std::string TaskWhere(DWORD address) {
    char where[16]; AddressText(address,where,sizeof(where));
    const Console* c=ConsoleIfKnown(address);
    std::string name=c ? NameOf(*c) : std::string();
    return name.empty() ? std::string(where) : name+" ("+where+")";
}

// Runs a console's queue, oldest first, until it's empty.
void CopyWorker(DWORD at) {
    for(;;) {
        std::shared_ptr<ContentCopy> job;
        {
            std::lock_guard<std::mutex> hold(CopyLock);
            for(size_t i=0;i<Copies.size() && !job;++i) if(Copies[i]->address==at && Copies[i]->state=="queued") job=Copies[i];
            if(!job) { CopyWorkers.erase(at); return; }
            job->state="copying"; job->startedAt=(long long)time(NULL); job->began=Now();
        }
        long long task=tasks::Begin("console",CopyTaskName(*job),TaskWhere(at),job->id);
        ContentCopy* followed=job.get();
        tasks::Follow(task,[followed](std::string& detail, double& done, double& total) {
            std::lock_guard<std::mutex> hold(CopyLock);
            detail=followed->current.empty() ? followed->phase : "Sending "+followed->current;
            done=double(followed->done); total=double(followed->total);
        });
        job->run(job);
        // A job that returned without ending (it shouldn't) mustn't hold the queue.
        EndCopy(*job,ConsoleIfKnown(at),"failed","It stopped without saying why.");
        std::string state, error;
        { std::lock_guard<std::mutex> hold(CopyLock); state=job->state; error=job->error; }
        tasks::End(task,state=="done",error,state=="stopped");
    }
}

// GET /api/tasks: what runs, waits, ran and runs by itself (see tasks.h).
void TasksState(web::Reply& out) {
    web::Json j;
    long long now=(long long)time(NULL);
    j.Open('{').Set("now",now);
    tasks::Write(j,now);
    j.Key("queued").Open('[');
    {
        std::lock_guard<std::mutex> hold(CompressLock);
        for(size_t i=0;i<CompressQueue.size();++i)
            j.Open('{').Set("kind","compress").Set("name",config::ToUtf8("Compress "+CompressQueue[i].name)).Set("where",config::ToUtf8(CompressQueue[i].output.substr(0,CompressQueue[i].output.find_last_of("/\\")))).Close('}');
    }
    std::vector<std::shared_ptr<ContentCopy> > waiting;
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        for(size_t i=0;i<Copies.size();++i) if(Copies[i]->state=="queued") waiting.push_back(Copies[i]);
    }
    for(size_t i=0;i<waiting.size();++i)
        j.Open('{').Set("kind","console").Set("name",config::ToUtf8(CopyTaskName(*waiting[i]))).Set("where",config::ToUtf8(TaskWhere(waiting[i]->address)))
         .Set("ref",(long long)waiting[i]->id).Set("since",waiting[i]->queuedAt).Close('}');
    j.Close(']').Close('}');
    out.body=j.Text();
}

// Makes the folders of an FTP path (a file's), from below root, a level at a time.
bool MakeFolders(FtpClient& ftp, const std::string& path, size_t from, std::string& error) {
    for(size_t at=path.find('/',from+1);at!=std::string::npos;at=path.find('/',at+1)) {
        std::string step=path.substr(0,at);
        if(ftp.Enters(step.c_str())) continue;
        // A failed MKD costs FtpDll's connection: only for one that isn't there.
        if(ftp.Code()/100!=5 || !ftp.MakeFolder(step.c_str())) { error="Couldn't make "+step+" on the console: "+ftp.Error(); return false; }
    }
    return true;
}

// The size of a file on the console, by its folder's listing; -1 if it isn't there.
long long RemoteSize(FtpClient& ftp, const std::string& path) {
    size_t slash=path.find_last_of('/');
    std::vector<FtpEntry> there;
    if(slash==std::string::npos || !ftp.List(path.substr(0,slash).c_str(),there)) return -1;
    for(size_t k=0;k<there.size();++k)
        if(!there[k].folder && !_stricmp(there[k].name.c_str(),path.c_str()+slash+1)) return (long long)there[k].size;
    return -1;
}

// Opens the console's FTP for a job, after a push or save session that
// started first: never beside one (see PushMark).
bool OpenFor(ContentCopy& c, FtpClient& ftp, const Console* console) {
    if(!WaitForPush(c.address)) { EndCopy(c,console,"failed","Its game folders or saves are still being written. Try again in a minute."); return false; }
    if(ftp.Open()) return true;
    EndCopy(c,console,"failed",std::string(ftp.Error())+". Start Aurora on the console and try again.");
    return false;
}

// Copies the install disc's packages to the console, leaving out each one
// already there at its full size; a package cut short is deleted, so the
// launcher never takes it for installed.
void CopyContent(std::shared_ptr<ContentCopy> job, IsoFile disc) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    IsoReader reader;
    if(!reader.Open(disc)) { EndCopy(c,console,"failed",WithoutIso(disc.name)+" can't be read here: "+reader.Note()); return; }
    for(size_t i=0;i<disc.packages.size();++i) {
        const Package& p=disc.packages[i];
        { std::lock_guard<std::mutex> hold(CopyLock); c.file=int(i+1); c.current=p.path.substr(p.path.find_last_of('\\')+1); }
        if(c.stop) { EndCopy(c,console,"stopped",""); return; }
        std::string remote=std::string(ContentRoot)+"/"+p.path;
        for(size_t k=0;k<remote.size();++k) if(remote[k]=='\\') remote[k]='/';
        std::string error;
        if(!MakeFolders(ftp,remote,strlen(ContentRoot)-1,error)) { EndCopy(c,console,"failed",error); return; }
        if(RemoteSize(ftp,remote)==(long long)p.size) {
            Log("Xbox %s: %s is installed already (%llu bytes).",c.console.c_str(),remote.c_str(),(unsigned long long)p.size);
            std::lock_guard<std::mutex> hold(CopyLock);
            c.done+=p.size; ++c.skipped;
            continue;
        }
        U64 at=0,size=0;
        std::string source=std::string("content\\")+(p.source.empty() ? p.path : p.source);
        if(!reader.Locate(source,at,size) || size!=p.size) {
            EndCopy(c,console,"failed","Couldn't find "+source+" on "+WithoutIso(disc.name)+" any more");
            return;
        }
        Log("Xbox %s: copying %s (%llu bytes) to %s.",c.console.c_str(),source.c_str(),(unsigned long long)p.size,remote.c_str());
        U64 before=c.done;
        bool ok=ftp.StoreFrom(remote.c_str(),p.size,
            [&](U64 offset, unsigned char* data, DWORD length) { return reader.Read(at+offset,data,length); },
            [&](U64 sent) {
                std::lock_guard<std::mutex> hold(CopyLock);
                c.copied+=before+sent-c.done; c.done=before+sent;
                return !c.stop.load();
            });
        if(!ok) {
            std::string why=ftp.Error();
            if(!ftp.Delete(remote.c_str()) && !ftp.Missing()) Log("Xbox %s: couldn't delete the part of %s that was sent: %s",c.console.c_str(),remote.c_str(),ftp.Error());
            if(c.stop) EndCopy(c,console,"stopped","");
            else EndCopy(c,console,"failed","Sending "+remote+" stopped: "+why);
            return;
        }
    }
    ftp.Close();
    EndCopy(c,console,"done","");
}

// The console a copy goes to: address, or with none the only console; never
// one this server doesn't know, nor one in a game (its FTP server only runs
// in Aurora).
bool CopyTarget(const std::string& address, DWORD& at, std::string& error) {
    std::vector<Console*> consoles=AllConsoles();
    Options o=Current();
    at=INADDR_NONE;
    if(address.empty()) {
        if(consoles.empty()) { error="No console has connected yet."; return false; }
        if(consoles.size()>1) { error="Choose the console to copy it to."; return false; }
        at=consoles[0]->address;
    } else {
        at=inet_addr(address.c_str());
        // Only a console this server knows: the button mustn't send files anywhere else.
        bool known=std::find(o.xboxes.begin(),o.xboxes.end(),at)!=o.xboxes.end();
        for(size_t i=0;i<consoles.size() && !known;++i) known=consoles[i]->address==at;
        if(at==INADDR_NONE || !known) { error="There's no console at "+address+"."; return false; }
    }
    Console* console=ConsoleIfKnown(at);
    if(console) {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(console->connections>0 && !console->mounted.empty() && !console->inAurora) {
            error=std::string(console->text)+" is playing a game. Go back to Aurora first; its FTP server only runs there.";
            return false;
        }
    }
    return true;
}

// Puts job at the end of the console's queue, unless the same is in it
// already, and starts the queue if it isn't running.
bool AddCopy(std::shared_ptr<ContentCopy> job, DWORD at, std::string& error) {
    char text[16]; AddressText(at,text,sizeof(text));
    job->address=at; job->console=text;
    job->state="queued"; job->queuedAt=(long long)time(NULL);
    if(job->kind.empty()) job->kind=job->whole ? "game" : "content";
    std::lock_guard<std::mutex> hold(CopyLock);
    int ended=0;
    for(size_t i=Copies.size();i-->0;) {
        ContentCopy& c=*Copies[i];
        if(c.address!=at) continue;
        bool waiting=c.state=="queued" || c.state=="copying";
        if(waiting && c.kind==job->kind && c.game==job->game && c.disc==job->disc && c.key==job->key) {
            error=c.game+(c.state=="queued" ? " is in "+std::string(text)+"'s queue already." : " is being copied to "+std::string(text)+" already.");
            return false;
        }
        // The latest few finished ones stay, for the dashboard to show how they ended.
        if(!waiting && ++ended>12) Copies.erase(Copies.begin()+long(i));
    }
    job->id=NextCopyId++;
    Copies.push_back(job);
    if(CopyWorkers.insert(at).second) std::thread(CopyWorker,at).detach();
    return true;
}

std::string ToLowerAscii(std::string text) {
    for(size_t i=0;i<text.size();++i) text[i]=char(tolower((unsigned char)text[i]));
    return text;
}

// Copies a game to the console as a Games on Demand package, made from its
// disc while it is sent (see GodPackage): first reads the disc for the
// hashes, then sends the Data files, leaving out each one already there at
// its full size, so a copy stopped part way goes on where it was, and the
// header last, so Aurora never lists a package that isn't whole. A file cut
// short is deleted.
// A game a copy just put on the console, in its installed games, so the
// dashboard shows it there before the next look (the push's).
void MarkInstalled(DWORD address, DWORD titleId, int disc, const std::string& path, bool god) {
    Console* known=ConsoleIfKnown(address);
    if(!known || !titleId) return;
    std::lock_guard<std::mutex> hold(ConsoleLock);
    std::vector<InstalledGame>& list=known->installed;
    for(size_t i=0;i<list.size();++i) if(!_stricmp(list[i].path.c_str(),path.c_str())) return;
    InstalledGame game; game.titleId=titleId; game.disc=disc ? disc : 1; game.path=path; game.god=god;
    list.push_back(game);
}

// Whether Data<part> at remote on the console, there at its full size, is
// the one god makes: its master hash block (its first 4 KB, which hashes the
// rest) is the same. Another package of the disc (iso2god's has the same
// name, its parts the same sizes) is sent again, never mixed with this one.
bool SamePartThere(FtpClient& ftp, GodPackage& god, int part, const std::string& remote) {
    std::vector<unsigned char> there, made(4096);
    return ftp.RetrieveHead(remote.c_str(),there,made.size()) && there.size()==made.size() && god.Part(part,0,made.data(),DWORD(made.size())) && there==made;
}

void CopyGame(std::shared_ptr<ContentCopy> job, IsoFile disc) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    IsoReader reader;
    if(!reader.Open(disc)) { EndCopy(c,console,"failed",WithoutIso(disc.name)+" can't be read here: "+reader.Note()); return; }
    GodPackage god;
    std::string error;
    { std::lock_guard<std::mutex> hold(CopyLock); c.phase="prepare"; }
    // Named and with its icon in the Xbox home as a tile's package is (see GodArtFor).
    std::string title=c.game;
    std::vector<unsigned char> icon;
    if(disc.titleId) { GodArt art=GodArtFor(o,disc.titleId,disc.name); title=art.name; icon=art.icon; god.SetIcon(icon); }
    bool made=god.Make(reader,title,[&](U64 done, U64 total) {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.done=done; c.total=total;
        return !c.stop.load();
    },error);
    if(!made) {
        if(c.stop) EndCopy(c,console,"stopped","");
        else EndCopy(c,console,"failed",WithoutIso(disc.name)+" can't be made a Games on Demand package: "+error);
        return;
    }
    std::string folder=std::string(ContentRoot)+"/0000000000000000";
    std::string data=folder+"/"+god.Folder()+"/"+god.Name()+".data";
    for(size_t i=0;i<data.size();++i) if(data[i]=='\\') data[i]='/';
    std::string header=data.substr(0,data.size()-5);
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.phase="send"; c.folder=header.substr(0,header.find_last_of('/'));
        c.done=0; c.copied=0; c.total=god.Bytes(); c.files=god.Parts()+1; c.began=Now();
    }
    Log("Xbox %s: sending %s as Games on Demand: %d Data file(s) and a header, %s, to %s.",c.console.c_str(),c.game.c_str(),god.Parts(),
        SizeText(c.total).c_str(),header.c_str());
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    // Content\0000000000000000\<Title ID>\00007000\<Media ID>.data, a folder at a time.
    if(!MakeFolders(ftp,data+"/",strlen(ContentRoot)-1,error)) { EndCopy(c,console,"failed",error); return; }
    // A whole package there already: nothing to send. One copied before its
    // icon could be found gets it now, in its header alone (see RepairGodIcons).
    if(RemoteSize(ftp,header)==(long long)god.Header().size()) {
        Log("Xbox %s: %s is there already.",c.console.c_str(),header.c_str());
        std::vector<unsigned char> there, original;
        if(!icon.empty() && ftp.Retrieve(header.c_str(),original,god.Header().size())) there=original;
        if(!there.empty() && GodHeaderPutIcon(there,icon)) {
            std::string why, saved;
            bool lost=false;
            if(StoreGodHeader(ftp,o,c.console,header,there,original,true,why,lost,saved)) {
                Log("Xbox %s: put %s's icon in %s, which had none, so the Xbox home shows it.",c.console.c_str(),c.game.c_str(),header.c_str());
                if(console) XboxEvent(*console,EventGood,c.game+"'s icon is back on the Xbox home");
            } else {
                Log("Xbox %s: couldn't put %s's icon in %s: %s%s",c.console.c_str(),c.game.c_str(),header.c_str(),why.c_str(),
                    lost ? "; nor could the header be put back as it was" : " (it's as it was)");
                // Cut short: the copy isn't done, and doing it again sends the header.
                if(lost) { ftp.Close(); EndCopy(c,console,"failed",GodHeaderLost(c.game,original,true,saved,header)+" (sending its icon stopped: "+why+")."); return; }
                ForgetGodIcon(c.console,header);  // Its next push tries again (RepairGodIcons).
            }
        }
        { std::lock_guard<std::mutex> hold(CopyLock); c.done=c.total; c.skipped=c.files; c.file=c.files; }
        ftp.Close();
        EndCopy(c,console,"done","");
        return;
    }
    std::vector<FtpEntry> there;
    std::map<std::string,U64> sizes;
    if(ftp.List(data.c_str(),there)) for(size_t k=0;k<there.size();++k) if(!there[k].folder) sizes[ToLowerAscii(there[k].name)]=there[k].size;
    for(int part=0;part<=god.Parts();++part) {
        bool last=part==god.Parts();
        char name[16]; _snprintf_s(name,sizeof(name),_TRUNCATE,"Data%04d",part);
        std::string remote=last ? header : data+"/"+name;
        U64 size=last ? god.Header().size() : god.PartSize(part);
        { std::lock_guard<std::mutex> hold(CopyLock); c.file=part+1; c.current=last ? god.Name() : name; }
        if(c.stop) { EndCopy(c,console,"stopped",""); return; }
        std::map<std::string,U64>::const_iterator old=last ? sizes.end() : sizes.find(ToLowerAscii(name));
        if(old!=sizes.end() && old->second==size && SamePartThere(ftp,god,part,remote)) {
            std::lock_guard<std::mutex> hold(CopyLock);
            c.done+=size; ++c.skipped;
            continue;
        }
        U64 before=c.done;
        bool ok=ftp.StoreFrom(remote.c_str(),size,
            [&](U64 offset, unsigned char* bytes, DWORD length) {
                if(!last) return god.Part(part,offset,bytes,length);
                memcpy(bytes,&god.Header()[size_t(offset)],length);
                return true;
            },
            [&](U64 sent) {
                std::lock_guard<std::mutex> hold(CopyLock);
                c.copied+=before+sent-c.done; c.done=before+sent;
                return !c.stop.load();
            });
        if(!ok) {
            std::string why=ftp.Error();
            if(!ftp.Delete(remote.c_str()) && !ftp.Missing()) Log("Xbox %s: couldn't delete the part of %s that was sent: %s",c.console.c_str(),remote.c_str(),ftp.Error());
            if(c.stop) EndCopy(c,console,"stopped","");
            else EndCopy(c,console,"failed","Sending "+remote+" stopped: "+why);
            return;
        }
    }
    std::string reply;
    if(ftp.Site((std::string("INITIATESCAN ")+folder).c_str(),reply) && reply.find("Unable")==std::string::npos)
        Log("Xbox %s: asked Aurora to scan %s, so it lists %s.",c.console.c_str(),folder.c_str(),c.game.c_str());
    else Log("Xbox %s: Aurora didn't start a scan of %s: %s",c.console.c_str(),folder.c_str(),reply.empty() ? ftp.Error() : reply.c_str());
    ftp.Close();
    MarkInstalled(c.address,disc.titleId,disc.disc,header,true);
    ForgetGodIcon(c.console,header);  // A new header: looked at again (RepairGodIcons).
    EndCopy(c,console,"done","");
}

// Copies an original Xbox game to the console's hard drive as an extracted
// game, its disc's files in a folder of GamesRoot, which Aurora starts in
// the console's emulator as any extracted original Xbox game. Files already
// there at their full size are left out, so a stopped copy goes on.
const char GamesRoot[] = "/Hdd1/Games";
void CopyGameFiles(std::shared_ptr<ContentCopy> job, IsoFile disc) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    IsoReader reader;
    if(!reader.Open(disc)) { EndCopy(c,console,"failed",WithoutIso(disc.name)+" can't be read here: "+reader.Note()); return; }
    std::vector<DiscFile> files;
    if(!reader.Files(files)) { EndCopy(c,console,"failed","The files on "+WithoutIso(disc.name)+" can't be read: "+reader.Note()); return; }
    U64 total=0;
    int count=0;
    for(size_t i=0;i<files.size();++i) {
        const DiscFile& f=files[i];
        if(f.path.empty() || f.path[f.path.size()-1]=='\\') continue;
        total+=f.size; ++count;
        // FATX takes names of up to 42 characters.
        std::string leaf=f.path.substr(f.path.find_last_of('\\')+1);
        if(leaf.size()>42) { EndCopy(c,console,"failed",f.path+" has a name too long for the console's hard drive (FATX takes 42 characters)"); return; }
    }
    std::string name=tu::FatxName(config::ToUtf8(WithoutIso(disc.name)));
    while(!name.empty() && (name.back()==' ' || name.back()=='.')) name.pop_back();
    if(name.empty()) { char text[12]; _snprintf_s(text,sizeof(text),_TRUNCATE,"%08X",(unsigned)disc.titleId); name=text; }
    std::string root=std::string(GamesRoot)+"/"+name;
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.phase="send"; c.folder=root; c.total=total; c.files=count; c.done=0; c.copied=0; c.began=Now();
    }
    Log("Xbox %s: copying %s's %d files (%s) to %s.",c.console.c_str(),c.game.c_str(),count,SizeText(total).c_str(),root.c_str());
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    std::string error;
    if(!MakeFolders(ftp,root+"/",strlen("/Hdd1")-1,error)) { EndCopy(c,console,"failed",error); return; }
    std::map<std::string,std::map<std::string,U64> > listed;  // Folder (lower case): its files' sizes.
    int file=0;
    for(size_t i=0;i<files.size();++i) {
        const DiscFile& f=files[i];
        std::string remote=root+"/"+f.path;
        for(size_t k=0;k<remote.size();++k) if(remote[k]=='\\') remote[k]='/';
        if(c.stop) { EndCopy(c,console,"stopped",""); return; }
        if(remote[remote.size()-1]=='/') {
            remote.erase(remote.size()-1);
            if(!ftp.Enters(remote.c_str()) && (ftp.Code()/100!=5 || !ftp.MakeFolder(remote.c_str()))) {
                EndCopy(c,console,"failed","Couldn't make "+remote+" on the console: "+ftp.Error()); return;
            }
            continue;
        }
        size_t slash=remote.find_last_of('/');
        std::string folder=ToLowerAscii(remote.substr(0,slash)), leaf=ToLowerAscii(remote.substr(slash+1));
        if(!listed.count(folder)) {
            std::vector<FtpEntry> there;
            std::map<std::string,U64>& sizes=listed[folder];
            if(ftp.List(remote.substr(0,slash).c_str(),there)) for(size_t k=0;k<there.size();++k) if(!there[k].folder) sizes[ToLowerAscii(there[k].name)]=there[k].size;
        }
        { std::lock_guard<std::mutex> hold(CopyLock); c.file=++file; c.current=f.path; }
        std::map<std::string,U64>::const_iterator old=listed[folder].find(leaf);
        if(old!=listed[folder].end() && old->second==f.size) {
            std::lock_guard<std::mutex> hold(CopyLock);
            c.done+=f.size; ++c.skipped;
            continue;
        }
        U64 before=c.done;
        bool ok=ftp.StoreFrom(remote.c_str(),f.size,
            [&](U64 offset, unsigned char* data, DWORD length) { return reader.Read(f.at+offset,data,length); },
            [&](U64 sent) {
                std::lock_guard<std::mutex> hold(CopyLock);
                c.copied+=before+sent-c.done; c.done=before+sent;
                return !c.stop.load();
            });
        if(!ok) {
            std::string why=ftp.Error();
            if(!ftp.Delete(remote.c_str()) && !ftp.Missing()) Log("Xbox %s: couldn't delete the part of %s that was sent: %s",c.console.c_str(),remote.c_str(),ftp.Error());
            if(c.stop) EndCopy(c,console,"stopped","");
            else EndCopy(c,console,"failed","Sending "+remote+" stopped: "+why);
            return;
        }
    }
    std::string reply;
    if(ftp.Site((std::string("INITIATESCAN ")+GamesRoot).c_str(),reply) && reply.find("Unable")==std::string::npos)
        Log("Xbox %s: asked Aurora to scan %s, so it lists %s.",c.console.c_str(),GamesRoot,c.game.c_str());
    else Log("Xbox %s: Aurora didn't start a scan of %s: %s (add it under Settings, Content, Scan paths if Aurora doesn't list the game).",c.console.c_str(),GamesRoot,reply.empty() ? ftp.Error() : reply.c_str());
    ftp.Close();
    MarkInstalled(c.address,disc.titleId,1,root+"/default.xbe",false);
    EndCopy(c,console,"done","");
}


// Queues a disc for the console: as Games on Demand, or its content for an
// install disc (game: the game it's for, as listed), or its files for an
// original Xbox game.
bool QueueDisc(const IsoFile& disc, const std::string& game, DWORD at, std::string& error) {
    std::string name=config::ToUtf8(WithoutIso(disc.name));
    std::shared_ptr<ContentCopy> job(new ContentCopy);
    job->game=game.empty() ? name : game; job->disc=name;
    if(!disc.packages.empty() && (disc.role=="install" || disc.role=="content" || !disc.mediaId)) {
        job->kind="content";
        job->label=name+"'s content";
        job->files=int(disc.packages.size());
        for(size_t i=0;i<disc.packages.size();++i) job->total+=disc.packages[i].size;
        job->run=[disc](std::shared_ptr<ContentCopy> j) { CopyContent(j,disc); };
    } else if(disc.titleId && disc.mediaId) {
        job->kind="game"; job->whole=true;
        job->game=name; job->label=name;
        job->total=disc.size; job->files=1;
        job->run=[disc](std::shared_ptr<ContentCopy> j) { CopyGame(j,disc); };
    } else if(disc.titleId && !disc.mediaId) {
        job->kind="files"; job->game=name; job->label=name;
        job->total=disc.size; job->files=1;
        job->run=[disc](std::shared_ptr<ContentCopy> j) { CopyGameFiles(j,disc); };
    } else {
        error=name+" isn't a game that can be copied: it has no default.xex (or default.xbe) that says what it is.";
        return false;
    }
    if(!AddCopy(job,at,error)) return false;
    Log("Xbox %s: queued %s (%s, from %s).",job->console.c_str(),job->label.c_str(),job->kind.c_str(),disc.path.c_str());
    // A disc that's played and carries packages too (Splinter Cell:
    // Blacklist's second disc and its textures, Halo: CE Anniversary's
    // Reach maps): its content after it.
    if(job->kind=="game" && !disc.packages.empty()) {
        IsoFile content=disc;
        content.role="install";
        std::string why;
        if(!QueueDisc(content,name,at,why)) Log("Xbox %s: %s's content isn't queued: %s",job->console.c_str(),name.c_str(),why.c_str());
    }
    return true;
}

// Copy to Xbox: the game listed as name to the console at address (with
// none, the only console). A play disc brings its install disc's content
// along; all: every disc of the game, in disc order.
bool StartGameCopy(const web::Value& body, std::string& error) {
    std::string name, address;
    Text(body,"game",name);
    Text(body,"address",address);
    const web::Value* every=body.Get("all");
    bool all=every && every->type==web::Value::Bool && every->boolean;
    std::vector<std::pair<IsoFile,std::string> > discs;  // A disc, and the game it's for.
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        const IsoFile* g=NULL;
        for(size_t i=0;i<GamesList.size() && !g;++i) if(config::ToUtf8(WithoutIso(GamesList[i].name))==name) g=&GamesList[i];
        if(!g) { error="There's no game called "+name+" here."; return false; }
        std::vector<const IsoFile*> chosen;
        if(all && g->titleId) {
            for(size_t i=0;i<GamesList.size();++i) if(GamesList[i].titleId==g->titleId) chosen.push_back(&GamesList[i]);
            std::stable_sort(chosen.begin(),chosen.end(),[](const IsoFile* a, const IsoFile* b) {
                // Install discs after the game, as the game's content.
                bool ai=!a->packages.empty() && a->role=="install", bi=!b->packages.empty() && b->role=="install";
                return ai!=bi ? bi : a->disc<b->disc;
            });
        } else chosen.push_back(g);
        for(size_t i=0;i<chosen.size();++i) {
            const IsoFile* d=chosen[i];
            discs.push_back(std::make_pair(*d,std::string()));
            // A play disc's install content goes along.
            if(d->packages.empty() && !d->installDisc.empty())
                for(size_t k=0;k<GamesList.size();++k)
                    if(GamesList[k].name==d->installDisc && std::find(chosen.begin(),chosen.end(),&GamesList[k])==chosen.end())
                        discs.push_back(std::make_pair(GamesList[k],config::ToUtf8(WithoutIso(d->name))));
        }
    }
    DWORD at=INADDR_NONE;
    if(!CopyTarget(address,at,error)) return false;
    int queued=0;
    std::string why;
    for(size_t i=0;i<discs.size();++i) {
        std::string one;
        if(QueueDisc(discs[i].first,discs[i].second,at,one)) ++queued;
        else if(why.empty()) why=one;
    }
    if(!queued) { error=why; return false; }
    if(Console* console=ConsoleIfKnown(at)) XboxEvent(*console,EventInfo,queued>1 ? "Copying "+std::to_string(queued)+" discs of "+name+" to the hard drive" : "Copying "+name+" to the hard drive");
    return true;
}

// The Install content API of before: the content of name's install disc.
bool StartCopy(const web::Value& body, std::string& error) {
    std::string name, address;
    Text(body,"game",name);
    Text(body,"address",address);
    IsoFile disc;
    std::string game;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        const IsoFile* g=NULL;
        for(size_t i=0;i<GamesList.size() && !g;++i) if(config::ToUtf8(WithoutIso(GamesList[i].name))==name) g=&GamesList[i];
        if(!g) { error="There's no game called "+name+" here."; return false; }
        const IsoFile* carrier=g->packages.empty() ? NULL : g;
        for(size_t i=0;i<GamesList.size() && !carrier && !g->installDisc.empty();++i) if(GamesList[i].name==g->installDisc) carrier=&GamesList[i];
        if(!carrier) { error=name+" has no content to install."; return false; }
        disc=*carrier; game=config::ToUtf8(WithoutIso(g->name));
    }
    disc.role="install";  // Its content, even of a disc that's also played.
    DWORD at=INADDR_NONE;
    if(!CopyTarget(address,at,error)) return false;
    if(!QueueDisc(disc,game,at,error)) return false;
    if(Console* console=ConsoleIfKnown(at)) XboxEvent(*console,EventInfo,"Installing "+game+"'s content");
    return true;
}

// Consoles written to now, once for each push or save session writing there
// (CopyLock): their marks overlap (a push marks every second), so the last
// one to end lets a copy go.
std::multiset<DWORD> Writing;

PushMark::PushMark(DWORD at) : address(at), marked(false) {
    std::lock_guard<std::mutex> hold(CopyLock);
    for(size_t i=0;i<Copies.size();++i) if(Copies[i]->address==address && Copies[i]->state=="copying") return;
    Writing.insert(address); marked=true;
}

PushMark::~PushMark() {
    if(!marked) return;
    std::lock_guard<std::mutex> hold(CopyLock);
    std::multiset<DWORD>::iterator one=Writing.find(address);
    if(one!=Writing.end()) Writing.erase(one);
}

// Before a copy's first write: lets a push or save session that started
// before it finish. False if one still writes after two minutes.
bool WaitForPush(DWORD address) {
    for(int i=0;i<1200;++i) {
        { std::lock_guard<std::mutex> hold(CopyLock); if(!Writing.count(address)) return true; }
        Sleep(100);
    }
    return false;
}

// Stops the job id (one waiting is taken out of the queue), or with no id
// the one running on the console at address; all: that and its whole queue.
bool StopCopy(const web::Value& body, std::string& error) {
    std::string address;
    Text(body,"address",address);
    const web::Value* id=body.Get("id");
    const web::Value* every=body.Get("all");
    bool all=every && every->type==web::Value::Bool && every->boolean;
    int wanted=id && id->type==web::Value::Number ? int(id->number) : 0;
    std::vector<std::shared_ptr<ContentCopy> > dropped;
    bool found=false;
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        for(size_t i=0;i<Copies.size();++i) {
            ContentCopy& c=*Copies[i];
            if(wanted ? c.id!=wanted : c.console!=address) continue;
            if(c.state=="copying") { c.stop=true; found=true; }
            else if(c.state=="queued" && (wanted || all)) { dropped.push_back(Copies[i]); found=true; }
        }
    }
    for(size_t i=0;i<dropped.size();++i) EndCopy(*dropped[i],ConsoleIfKnown(dropped[i]->address),"stopped","");
    if(!found) error="Nothing is being copied to "+(address.empty() ? std::string("that console") : address)+".";
    return found;
}

void CopiesJson(web::Json& j) {
    std::lock_guard<std::mutex> hold(CopyLock);
    j.Key("installs").Open('[');
    std::map<DWORD,int> place;  // Each console's queue, counted.
    for(size_t i=0;i<Copies.size();++i) {
        const ContentCopy& c=*Copies[i];
        double seconds=(c.endedAt ? double(c.endedAt-c.startedAt) : Now()-c.began);
        j.Open('{').Set("id",c.id).Set("kind",c.kind).Set("label",c.label).Set("key",c.key).Set("folder",c.folder).Set("phase",c.phase).Set("address",c.console).Set("game",c.game).Set("disc",c.disc).Set("state",c.state).Set("error",config::ToUtf8(c.error)).Set("note",c.note);
        if(c.state=="queued") j.Set("place",++place[c.address]);
        j.Set("file",c.file).Set("files",c.files).Set("skipped",c.skipped).Set("current",c.current);
        j.Set("total",(unsigned long long)c.total).Set("done",(unsigned long long)c.done);
        j.Set("rate",c.state!="queued" && seconds>1 ? double(c.copied)/seconds : 0.0).Set("queued",c.queuedAt).Set("started",c.startedAt).Set("ended",c.endedAt).Close('}');
    }
    j.Close(']');
}

// Removing a game from a console's hard drive -----------------------------------
//
// Only the game's own copy: its Games on Demand package (the header file and
// its .data folder) or its extracted folder. Never its title updates, DLC,
// saves or other discs, which are in other folders.

// Deletes folder and everything in it, a level at a time.
bool DeleteTree(FtpClient& ftp, const std::string& folder, int depth, std::string& error) {
    if(depth>8) { error="It goes deeper than expected: "+folder; return false; }
    std::vector<FtpEntry> there;
    if(!ftp.List(folder.c_str(),there)) { error=std::string("Couldn't list ")+folder+": "+ftp.Error(); return false; }
    for(size_t i=0;i<there.size();++i) {
        const std::string& name=there[i].name;
        if(name=="." || name=="..") continue;
        std::string path=folder+"/"+name;
        if(there[i].folder) { if(!DeleteTree(ftp,path,depth+1,error)) return false; }
        else if(!ftp.Delete(path.c_str())) { error="Couldn't delete "+path+": "+ftp.Error(); return false; }
    }
    if(!ftp.RemoveFolder(folder.c_str())) { error="Couldn't remove "+folder+": "+ftp.Error(); return false; }
    return true;
}

// Whether path is a GOD package header the console has: <drive>/Content/0000000000000000/<Title ID>/00007000/<8 hex>.
bool GodHeaderPath(const std::string& path) {
    std::vector<std::string> parts;
    for(size_t at=1;at<=path.size();) {
        size_t end=path.find('/',at);
        if(end==std::string::npos) end=path.size();
        parts.push_back(path.substr(at,end-at));
        at=end+1;
    }
    if(path.empty() || path[0]!='/' || parts.size()!=6) return false;
    bool ok=false;
    HexName8(parts[3],ok);
    // The header's name: hex digits (the Media ID, or longer from other tools).
    bool name=parts[5].size()>=8 && parts[5].size()<=42;
    for(size_t i=0;i<parts[5].size() && name;++i) name=isxdigit((unsigned char)parts[5][i])!=0;
    return ok && name && !_stricmp(parts[1].c_str(),"Content") && parts[2]=="0000000000000000" && parts[4]=="00007000";
}

void RemoveGame(std::shared_ptr<ContentCopy> job, InstalledGame game) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    std::string error;
    bool ok;
    if(game.god) {
        { std::lock_guard<std::mutex> hold(CopyLock); c.folder=game.path; }
        // The header first: without it Aurora no longer lists a package part gone.
        ok=ftp.Delete(game.path.c_str()) || ftp.Missing();
        if(!ok) error="Couldn't delete "+game.path+": "+ftp.Error();
        std::string data=game.path+".data";
        if(ok && ftp.Enters(data.c_str())) ok=DeleteTree(ftp,data,0,error);
        // Its 00007000 folder too, once nothing else is in it.
        std::string parent=game.path.substr(0,game.path.find_last_of('/'));
        std::vector<FtpEntry> left;
        if(ok && ftp.List(parent.c_str(),left) && left.empty()) ftp.RemoveFolder(parent.c_str());
    } else {
        std::string folder=game.path.substr(0,game.path.find_last_of('/'));
        { std::lock_guard<std::mutex> hold(CopyLock); c.folder=folder; }
        ok=DeleteTree(ftp,folder,0,error);
    }
    ftp.Close();
    if(!ok) { EndCopy(c,console,"failed",error); return; }
    if(Console* known=ConsoleIfKnown(c.address)) {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        std::vector<InstalledGame>& list=known->installed;
        for(size_t i=0;i<list.size();++i) if(list[i].path==game.path) { list.erase(list.begin()+long(i)); break; }
    }
    EndCopy(c,console,"done","");
}

// POST /api/console/remove {game, address}: the game's installed copy on that console.
bool StartRemove(const web::Value& body, std::string& error) {
    std::string name, address;
    Text(body,"game",name); Text(body,"address",address);
    IsoFile g;
    bool found=false;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size() && !found;++i) if(config::ToUtf8(WithoutIso(GamesList[i].name))==name) { g=GamesList[i]; found=true; }
    }
    if(!found || !g.titleId) { error="There's no game called "+name+" here."; return false; }
    DWORD at=INADDR_NONE;
    if(!CopyTarget(address,at,error)) return false;
    Console* console=ConsoleIfKnown(at);
    if(!console) { error="That console hasn't used NetDisc360 since it started."; return false; }
    InstalledGame copy;
    bool has=false;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<console->installed.size() && !has;++i)
            if(console->installed[i].titleId==g.titleId && console->installed[i].disc==g.disc) { copy=console->installed[i]; has=true; }
    }
    if(!has) { error=name+" isn't installed on "+address+" (as far as its last look found)."; return false; }
    // Only what can be nothing but the game's own copy.
    Options o=Current();
    if(copy.god ? !GodHeaderPath(copy.path) : false) { error="Its copy isn't where a Games on Demand package goes ("+copy.path+"); remove it by hand."; return false; }
    if(!copy.god) {
        std::string folder=copy.path.substr(0,copy.path.find_last_of('/'));
        std::vector<std::string> roots=InstalledFolders(o.installedFolders);
        bool under=false;
        for(size_t i=0;i<roots.size();++i)
            if(folder.size()>roots[i].size()+1 && !_strnicmp(folder.c_str(),roots[i].c_str(),roots[i].size()) && folder[roots[i].size()]=='/') under=true;
        std::string lower=ToLowerAscii(folder);
        if(!under || lower.find(ToLowerAscii(o.aurora))==0 || lower.find(ToLowerAscii(o.xboxFolder))==0) {
            error="Its folder ("+folder+") isn't one this removes; remove it by hand.";
            return false;
        }
    }
    std::shared_ptr<ContentCopy> job(new ContentCopy);
    job->kind="remove"; job->game=name; job->disc=name; job->label="Remove "+name;
    job->run=[copy](std::shared_ptr<ContentCopy> j) { RemoveGame(j,copy); };
    if(!AddCopy(job,at,error)) return false;
    Log("Xbox %s: removing %s from its hard drive (%s).",job->console.c_str(),name.c_str(),copy.path.c_str());
    return true;
}

// Title updates ----------------------------------------------------------------
//
// The dashboard looks up a game's title updates on XboxUnity (see
// titleupdates.h), keeps those it downloads in the folder chosen in Settings
// (<Title ID>\<its id>\, see TuCacheFolder), and puts one on a console through the console's
// queue, where Aurora would put it: Content\0000000000000000\<Title
// ID>\000B0000 or Hdd1:\Cache. What a console has is read from those folders
// (a check, also queued); an update is known as XboxUnity's by its size, or
// by the name it was downloaded under. Older updates of the same disc are
// moved out of the way (to <NetISO folder>\NetDisc360\Title updates), never
// deleted, so the console uses the one put there. Like Aurora's title update
// manager, a console's updates can be switched: one moved aside, or one in
// Aurora's own store (Data\TitleUpdates, only read), is made the one it
// uses, or the game's updates are all moved aside. Only the PC goes online.
// XboxUnity's list of a game's updates, as last got (fetchedAt), and why
// asking again last failed (failedAt; error), which leaves the list as it
// was. By the clock (time()), as the list kept on disk is from days ago.
struct TuTitle {
    std::vector<tu::Offer> offers;
    long long fetchedAt, failedAt;  // time(); 0: never.
    std::string error;
    TuTitle() : fetchedAt(0), failedAt(0) {}
};
double TuAge(long long at) { return double((long long)time(NULL)-at); }
// An update file on a console.
struct TuFile {
    std::string path, name;  // FTP path, and its name.
    U64 size;
    DWORD titleId, mediaId;  // From its header (0 if it has none that says).
    std::string displayName, contentId;  // contentId: see tu::PackageHeader.
    std::string where;  // "live": where the console loads it; "aside": moved out of the way by this server; "aurora": in Aurora's own store.
    DWORD version;      // From its header.
    TuFile() : size(0), titleId(0), mediaId(0), where("live"), version(0) {}
};
// A Cache update with no header that says whose it is: only one downloaded
// here is known to be a game's (by its name). One Aurora downloaded can be a
// package like those in 000B0000, and is known by its header like them.
bool TuHeaderless(const TuFile& f) {
    return !f.path.compare(0,strlen(tu::CacheFolder),tu::CacheFolder) && !f.titleId;
}
struct ConsoleTus {
    long long checkedAt;  // time(); 0: never.
    std::vector<TuFile> files;
    std::string error;
    std::set<DWORD> titles;  // The Title IDs the latest whole check looked for.
    long long autoAt;        // When TuAutoLoop last queued a check of it (time()); 0: never.
    ConsoleTus() : checkedAt(0), autoAt(0) {}
};
std::mutex TuLock;
std::map<DWORD,TuTitle> TuInfo;          // By Title ID.
std::map<DWORD,ConsoleTus> TuConsoles;   // By console address.
struct TuScanState { bool running; int done, total, found; long long startedAt, endedAt; TuScanState() : running(false), done(0), total(0), found(0), startedAt(0), endedAt(0) {} } TuScan;

const char TuBackupFolder[] = "Title updates";
// How long XboxUnity's list for a game is used before it's asked again: a
// week for the dashboard's views and Install, as XboxUnity has its outages
// (TuAutoLoop gets it again each day by itself); 6 h for the scan of the
// whole library. Once a list was got, it stays in use while XboxUnity can't
// be asked (see LookupTus). A list that couldn't be got isn't asked again
// for TuFailWait, but for Try again.
// A list once got is kept and used as it is, for the dashboard's views, a
// download and a transfer alike: only the daily look-up (TuAutoLoop), Look
// up now and a game's Look up again ask XboxUnity anew.
const double TuFresh = 1e18, TuScanFresh = 6*3600, TuFailWait = 600;
// TuAutoLoop: each game looked up on XboxUnity and each console checked
// again after a day; a look-up or check that failed is tried again after an
// hour (Options::tuAutoRetry).
const double TuAutoEvery = 24*3600;
// XboxUnity's latest answer for a game, kept next to its downloads
// (TitleUpdates\<Title ID>\xboxunity.json) so a restart doesn't ask again:
// the time it was asked (time()) on the first line, then the answer.
const char TuInfoFile[] = "xboxunity.json";

// The folder the user chose for title updates on this computer (Settings,
// Title updates): <Title ID>\<update id>\<file> for each download,
// <Title ID>\xboxunity.json for XboxUnity's list, Consoles\<address>.json
// for each console's last check. Empty until it's chosen: nothing of title
// updates works before (TuNoFolder).
std::string TuCacheFolder(const Options& o) { return o.tuFolder; }
const char TuNoFolder[] = "Choose where title updates are kept on this computer first: Settings, Title updates.";
const char TuConsolesFolder[] = "Consoles";
// Where they were kept before the folder was the user's to choose: next to the settings.
std::string TuOldFolder(const Options& o) {
    return o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"TitleUpdates";
}
// What the page offers before one is chosen: "Title updates" next to the first game folder.
std::string TuFolderSuggestion(const Options& o) {
    if(o.folders.empty()) return std::string();
    std::string first=config::ToUtf8(o.folders[0]);
    while(first.size()>3 && (first[first.size()-1]=='/' || first[first.size()-1]=='\\')) first.erase(first.size()-1);
    size_t cut=first.find_last_of("/\\");
    if(cut==std::string::npos) return std::string();
    return first.substr(0,cut+1)+"Title updates";
}
std::string AddressName(DWORD address) { in_addr a; a.s_addr=address; return inet_ntoa(a); }

// The update id of titleId this PC has a copy of: its path and name; false if none.
bool TuCached(const Options& o, DWORD titleId, const std::string& id, std::string& path, std::string& name) {
    std::string root=TuCacheFolder(o);
    if(root.empty()) return false;
    std::string folder=root+"/"+Hex8(titleId)+"/"+tu::FatxName(id);
    std::vector<config::Entry> files=config::Files(folder);
    for(size_t i=0;i<files.size();++i) {
        if(files[i].name.empty() || files[i].name[0]=='.') continue;
        path=folder+"/"+files[i].name; name=files[i].name;
        return true;
    }
    return false;
}

// Which of XboxUnity's updates f is: by its Content ID, or for a Cache
// update (no header), the one downloaded here under that name; -1 if none.
int TuOfferOf(const Options& o, DWORD titleId, const TuFile& f, const std::vector<tu::Offer>& offers) {
    for(size_t u=0;u<offers.size();++u) if(!f.contentId.empty() && f.contentId==offers[u].hash) return int(u);
    if(!f.contentId.empty()) return -1;
    for(size_t u=0;u<offers.size();++u) {
        std::string path, cached;
        if(TuCached(o,titleId,offers[u].id,path,cached) && !_stricmp(tu::FatxName(cached).c_str(),f.name.c_str())) return int(u);
    }
    return -1;
}

// The update's number as XboxUnity counts it (a header's can be one lower), else its header's.
int TuNumber(const TuFile& f, int offer, const std::vector<tu::Offer>& offers) {
    return offer>=0 && offers[size_t(offer)].version>0 ? offers[size_t(offer)].version : int(f.version);
}

// XboxUnity's answer for titleId kept on this PC (see TuInfoFile), into
// TuInfo if it has nothing newer; under TuLock.
void TuInfoFromDisk(const Options& o, DWORD titleId) {
    std::string root=TuCacheFolder(o), text, error;
    std::map<DWORD,TuTitle>::const_iterator known=TuInfo.find(titleId);
    if(root.empty() || (known!=TuInfo.end() && known->second.fetchedAt)) return;
    if(!config::ReadFile(root+"/"+Hex8(titleId)+"/"+TuInfoFile,text,4<<20)) return;
    size_t line=text.find('\n');
    long long at=line==std::string::npos ? 0 : atoll(text.substr(0,line).c_str());
    std::vector<tu::Offer> offers;
    if(at<=0 || !tu::ParseInfo(text.substr(line+1),offers,error)) return;
    TuTitle& t=TuInfo[titleId];
    t.offers=offers;
    t.fetchedAt=at;
    ++TuVersion;
}

// A console's last check kept on this PC (Consoles\<address>.json), so the
// dashboard knows what a console had after a restart, and while it's off.
// Under TuLock.
void TuConsoleToDisk(const Options& o, DWORD address, const ConsoleTus& t) {
    std::string root=TuCacheFolder(o);
    if(root.empty() || !t.checkedAt) return;
    web::Json j;
    j.Open('{').Set("checked",t.checkedAt).Key("titles").Open('[');
    for(std::set<DWORD>::const_iterator i=t.titles.begin();i!=t.titles.end();++i) j.String(Hex8(*i));
    j.Close(']').Key("files").Open('[');
    for(size_t i=0;i<t.files.size();++i) {
        const TuFile& f=t.files[i];
        j.Open('{').Set("path",f.path).Set("name",f.name).Set("size",(unsigned long long)f.size).Set("titleId",Hex8(f.titleId)).Set("mediaId",Hex8(f.mediaId))
         .Set("title",f.displayName).Set("contentId",f.contentId).Set("where",f.where).Set("version",(long long)f.version).Close('}');
    }
    j.Close(']').Close('}');
    std::string folder=root+"/"+TuConsolesFolder;
    config::MakeFolder(root); config::MakeFolder(folder);
    config::WriteFile(folder+"/"+AddressName(address)+".json",j.Text(),false);
}
// Every console's kept check, for those with none in memory yet. Under TuLock.
void TuConsolesFromDisk(const Options& o) {
    std::string root=TuCacheFolder(o);
    if(root.empty()) return;
    std::string folder=root+"/"+TuConsolesFolder;
    std::vector<config::Entry> files=config::Files(folder);
    for(size_t i=0;i<files.size();++i) {
        const std::string& name=files[i].name;
        if(name.size()<6 || name.compare(name.size()-5,5,".json")) continue;
        DWORD address=inet_addr(name.substr(0,name.size()-5).c_str());
        if(address==INADDR_NONE || !address) continue;
        std::map<DWORD,ConsoleTus>::const_iterator known=TuConsoles.find(address);
        if(known!=TuConsoles.end() && known->second.checkedAt) continue;
        std::string text;
        web::Value v;
        if(!config::ReadFile(folder+"/"+name,text,8<<20) || !web::Parse(text,v) || v.type!=web::Value::Object) continue;
        const web::Value* checked=v.Get("checked"), * titles=v.Get("titles"), * list=v.Get("files");
        if(!checked || checked->type!=web::Value::Number || checked->number<=0 || !list || list->type!=web::Value::Array) continue;
        ConsoleTus t;
        t.checkedAt=(long long)checked->number;
        if(titles && titles->type==web::Value::Array)
            for(size_t k=0;k<titles->items.size();++k) if(titles->items[k].type==web::Value::String) t.titles.insert(DWORD(strtoul(titles->items[k].text.c_str(),NULL,16)));
        for(size_t k=0;k<list->items.size();++k) {
            const web::Value& e=list->items[k];
            if(e.type!=web::Value::Object) continue;
            struct Field { static std::string Of(const web::Value& e, const char* key) { const web::Value* f=e.Get(key); return f && f->type==web::Value::String ? f->text : std::string(); }
                           static double Number(const web::Value& e, const char* key) { const web::Value* f=e.Get(key); return f && f->type==web::Value::Number ? f->number : 0; } };
            TuFile f;
            f.path=Field::Of(e,"path"); f.name=Field::Of(e,"name"); f.size=U64(Field::Number(e,"size"));
            f.titleId=DWORD(strtoul(Field::Of(e,"titleId").c_str(),NULL,16)); f.mediaId=DWORD(strtoul(Field::Of(e,"mediaId").c_str(),NULL,16));
            f.displayName=Field::Of(e,"title"); f.contentId=Field::Of(e,"contentId"); f.where=Field::Of(e,"where"); f.version=DWORD(Field::Number(e,"version"));
            if(f.path.empty() || f.name.empty() || (f.where!="live" && f.where!="aside" && f.where!="aurora")) continue;
            t.files.push_back(f);
        }
        ConsoleTus& into=TuConsoles[address];
        long long autoAt=into.autoAt;
        into=t; into.autoAt=autoAt;
        ++TuVersion;
    }
}

// How many update files this PC keeps, and their size: counted again only
// when something of title updates changed.
void TuKept(const Options& o, int& count, U64& bytes) {
    static std::mutex lock;
    static long long version=-1;
    static std::string of;
    static int keptCount=0;
    static U64 keptBytes=0;
    std::lock_guard<std::mutex> hold(lock);
    std::string root=TuCacheFolder(o);
    long long now=TuVersion;
    if(version!=now || of!=root) {
        keptCount=0; keptBytes=0;
        std::vector<config::Entry> titles=root.empty() ? std::vector<config::Entry>() : config::Folders(root);
        for(size_t i=0;i<titles.size();++i) {
            if(titles[i].name==TuConsolesFolder) continue;
            std::vector<config::Entry> ids=config::Folders(root+"/"+titles[i].name);
            for(size_t k=0;k<ids.size();++k) {
                std::vector<config::Entry> files=config::Files(root+"/"+titles[i].name+"/"+ids[k].name);
                for(size_t f=0;f<files.size();++f) if(!files[f].name.empty() && files[f].name[0]!='.') { ++keptCount; keptBytes+=U64(std::max(0LL,files[f].size)); }
            }
        }
        version=now; of=root;
    }
    count=keptCount; bytes=keptBytes;
}

// Everything in from (two folders deep: <Title ID>\<id>\<file>, and the
// files next to those) that to hasn't got, brought over: a folder is moved
// when that works (the same drive), else its files are copied and stay
// where they were. Nothing is deleted.
int TuBringOver(const std::string& from, const std::string& to, int depth) {
    int brought=0;
    config::MakeFolder(to);
    std::vector<config::Entry> folders=config::Folders(from);
    for(size_t i=0;i<folders.size();++i) {
        std::string a=from+"/"+folders[i].name, b=to+"/"+folders[i].name;
        if(!config::IsFolder(config::FromUtf8(b)) && !rename(config::FromUtf8(a).c_str(),config::FromUtf8(b).c_str())) { ++brought; continue; }
        if(depth>0) brought+=TuBringOver(a,b,depth-1);
    }
    std::vector<config::Entry> files=config::Files(from);
    for(size_t i=0;i<files.size();++i) {
        std::string a=from+"/"+files[i].name, b=to+"/"+files[i].name, data;
        long long size=0, stamp=0;
        if(config::Stamp(b,size,stamp)) continue;
        if(config::ReadFile(a,data,size_t(1)<<30) && config::WriteFile(b,data,false)) ++brought;
    }
    return brought;
}

std::set<DWORD> TuLoaded;  // The titles whose kept list was looked for on this PC (TuAutoLoop); under TuLock.
bool TuConsolesLoaded;     // The consoles' kept checks were read; under TuLock.

// The folder for title updates was chosen, or changed: what the old place
// holds (the one before, or TitleUpdates next to the settings from before
// the folder was a setting) comes along, so nothing is downloaded or looked
// up twice, and what's kept is read from the new place.
void TuFolderChanged(const std::string& from, const std::string& to) {
    Options o=Current();
    std::string old=from.empty() ? TuOldFolder(o) : from;
    if(!old.empty() && !to.empty() && old!=to && config::IsFolder(config::FromUtf8(old))) {
        int brought=TuBringOver(old,to,2);
        if(brought) Log("Title updates: brought what was kept in %s over to %s.",old.c_str(),to.c_str());
    }
    std::lock_guard<std::mutex> hold(TuLock);
    TuLoaded.clear(); TuConsolesLoaded=false;
    ++TuVersion;
}

// Why asking XboxUnity failed, with what still works when it's XboxUnity's
// trouble (not this computer's network): updates on this PC need no XboxUnity.
std::string TuTrouble(const std::string& error, tu::Failure failure) {
    return failure==tu::Offline ? error : error+" Updates already on this PC still install; try again later.";
}

// Roughly how long, for the log: "5 min", "3 h", "2 days".
std::string AgeText(double seconds) {
    if(seconds<3600) return Count(int(seconds/60),"min","min");
    if(seconds<2*86400) return Count(int(seconds/3600),"h","h");
    return Count(int(seconds/86400),"day","days");
}

// XboxUnity's updates for titleId, asked again when older than fresh (or
// refresh). When XboxUnity can't be asked, the list got before (any age, as
// kept on disk) is the answer, so its updates still install; error is only
// for a game with no list yet. A good list is never replaced by an error.
// failed, if given, says why XboxUnity couldn't be asked (tu::Fine if it was, or wasn't asked).
bool LookupTus(DWORD titleId, bool refresh, std::vector<tu::Offer>& offers, std::string& error, double fresh=TuFresh, tu::Failure* failed=NULL) {
    Options o=Current();
    {
        std::lock_guard<std::mutex> hold(TuLock);
        TuInfoFromDisk(o,titleId);
        std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(titleId);
        if(t!=TuInfo.end() && !refresh) {
            const TuTitle& k=t->second;
            bool failedLately=k.failedAt && TuAge(k.failedAt)<TuFailWait;
            if(k.fetchedAt && (TuAge(k.fetchedAt)<fresh || failedLately)) { offers=k.offers; error.clear(); return true; }
            if(failedLately) { error=k.error; return false; }
        }
    }
    std::string body, name;
    tu::Failure failure=tu::Fine;
    bool ok=tu::Get(tu::InfoUrl(o.xboxUnity,titleId),body,4<<20,name,error,0,"XboxUnity",&failure);
    if(ok && !tu::ParseInfo(body,offers,error)) { ok=false; failure=tu::Broken; }
    if(failed) *failed=ok ? tu::Fine : failure;
    std::string root=TuCacheFolder(o);
    if(ok && !root.empty()) {
        config::MakeFolder(root); config::MakeFolder(root+"/"+Hex8(titleId));
        config::WriteFile(root+"/"+Hex8(titleId)+"/"+TuInfoFile,std::to_string((long long)time(NULL))+"\n"+body,false);
    }
    std::lock_guard<std::mutex> hold(TuLock);
    TuTitle& t=TuInfo[titleId];
    ++TuVersion;
    if(ok) { t.offers=offers; t.fetchedAt=(long long)time(NULL); t.failedAt=0; t.error.clear(); return true; }
    t.error=TuTrouble(error,failure); t.failedAt=(long long)time(NULL);
    if(!t.fetchedAt) { error=t.error; return false; }
    Log("Couldn't ask XboxUnity for %s's title updates (%s); going by its list from %s ago.",Hex8(titleId).c_str(),error.c_str(),AgeText(TuAge(t.fetchedAt)).c_str());
    offers=t.offers; error.clear();
    return true;
}

// Updates being downloaded now, by XboxUnity's id: one download each, which
// every console's job that wants it waits for (it shows that one's progress),
// so consoles getting the same update at once don't each download it.
struct TuDownload { std::mutex running; U64 done, total; TuDownload() : done(0), total(0) {} };
std::mutex TuDownloadsLock;
std::map<std::string,std::shared_ptr<TuDownload> > TuDownloads;

// The update's file on this PC, downloading it from XboxUnity first if it
// isn't here; checked against XboxUnity's size and checksum when it gives them.
// got is told the bytes downloaded so far and the whole size (XboxUnity's,
// while the download doesn't say), also of another job's download it waits for.
bool FetchTu(const Options& o, DWORD titleId, const tu::Offer& offer, std::string& path, std::string& name, std::string& error,
             const std::function<void(U64,U64)>& got) {
    if(TuCached(o,titleId,offer.id,path,name)) return true;
    std::shared_ptr<TuDownload> download;
    {
        std::lock_guard<std::mutex> hold(TuDownloadsLock);
        std::shared_ptr<TuDownload>& d=TuDownloads[offer.id];
        if(!d) d.reset(new TuDownload);
        download=d;
    }
    while(!download->running.try_lock()) {
        U64 done, total;
        { std::lock_guard<std::mutex> hold(TuDownloadsLock); done=download->done; total=download->total; }
        if(got) got(done,total ? total : offer.size);
        Sleep(250);
    }
    struct Finish {  // The download is over (or wasn't needed): the next one starts afresh.
        std::shared_ptr<TuDownload> d; std::string id;
        ~Finish() {
            std::lock_guard<std::mutex> hold(TuDownloadsLock);
            d->done=d->total=0;
            std::map<std::string,std::shared_ptr<TuDownload> >::iterator f=TuDownloads.find(id);
            if(f!=TuDownloads.end() && f->second==d) TuDownloads.erase(f);
            d->running.unlock();
        }
    } finish={download,offer.id};
    // Got by the job that downloaded it while this one waited.
    if(TuCached(o,titleId,offer.id,path,name)) return true;
    std::string data;
    tu::Failure failure=tu::Fine;
    const tu::Progress progress=[&](size_t done, size_t total) {
        U64 whole=total ? U64(total) : offer.size;
        { std::lock_guard<std::mutex> hold(TuDownloadsLock); download->done=done; download->total=whole; }
        if(got) got(done,whole);
    };
    // This update isn't on this PC (else it was found above): unlike a list's
    // failure (TuTrouble), there's nothing to say of updates that are.
    if(!tu::Get(tu::FileUrl(o.xboxUnity,offer.id),data,size_t(1)<<30,name,error,tu::DownloadSeconds,"XboxUnity",&failure,&progress)) {
        if(failure!=tu::Offline) error+=" Try again later.";
        return false;
    }
    if(got) got(data.size(),data.size());
    if(offer.size && !tu::SameSize(data.size(),offer.size)) { error="XboxUnity's file isn't the size it lists ("+std::to_string(data.size())+" bytes, not "+std::to_string(offer.size)+"); try again later."; return false; }
    tu::PackageHeader header;
    bool package=tu::ReadPackageHeader(reinterpret_cast<const unsigned char*>(data.data()),data.size(),header);
    // XboxUnity's hash is a package's Content ID (the SHA-1 in its header);
    // for a file that isn't a package, the SHA-1 of the file.
    if(offer.hash.size()==40 && !(package && header.contentId==offer.hash) && tu::Sha1Hex(data.data(),data.size())!=offer.hash) {
        error="XboxUnity's file doesn't match the checksum it lists; try again later."; return false;
    }
    if(!offer.size && offer.hash.size()!=40 && !package) { error="XboxUnity sent something that isn't a title update."; return false; }
    if(package && header.titleId && header.titleId!=titleId) { error="XboxUnity's file is for another game ("+Hex8(header.titleId)+")."; return false; }
    name=tu::FatxName(name);
    if(name.empty()) name=tu::FatxName((package ? "tu" : "TU_")+offer.id);
    std::string root=TuCacheFolder(o);
    if(root.empty()) { error=TuNoFolder; return false; }
    std::string folder=root+"/"+Hex8(titleId)+"/"+tu::FatxName(offer.id);
    config::MakeFolder(root); config::MakeFolder(root+"/"+Hex8(titleId)); config::MakeFolder(folder);
    path=folder+"/"+name;
    if(!config::WriteFile(path,data,false)) { error="Couldn't keep the download in "+folder+"."; return false; }
    Log("Downloaded title update %d (%s) for %s from XboxUnity to %s.",offer.version,SizeText(data.size()).c_str(),Hex8(titleId).c_str(),path.c_str());
    ++TuVersion;
    return true;
}

// A file's header, into f (Cache updates have none).
void ReadTuHeader(FtpClient& ftp, TuFile& f) {
    std::vector<unsigned char> head;
    tu::PackageHeader h;
    if(ftp.RetrieveHead(f.path.c_str(),head,tu::PackageHeaderBytes) && tu::ReadPackageHeader(head.data(),head.size(),h)) {
        if(h.titleId) f.titleId=h.titleId;
        f.mediaId=h.mediaId; f.displayName=h.displayName; f.contentId=h.contentId; f.version=h.version;
    }
}

// The files in folder (none if it isn't there), and in its folders one level down.
void TuFilesIn(FtpClient& ftp, const std::string& folder, DWORD titleId, const char* where, std::vector<TuFile>& out, int depth) {
    if(!ftp.Enters(folder.c_str())) return;  // Aurora's FTP lists its top for a folder that isn't there.
    std::vector<FtpEntry> there;
    if(!ftp.List(folder.c_str(),there)) return;
    for(size_t i=0;i<there.size() && out.size()<1000;++i) {
        std::string path=folder+"/"+there[i].name;
        if(there[i].folder) { if(depth>0) TuFilesIn(ftp,path,titleId,where,out,depth-1); continue; }
        TuFile f; f.path=path; f.name=there[i].name; f.size=there[i].size; f.titleId=titleId; f.where=where;
        ReadTuHeader(ftp,f);
        out.push_back(f);
    }
}

std::string TuAsideFolder(const Options& o, DWORD titleId) {
    return XboxAppFolder(o)+"/"+TuBackupFolder+"/"+Hex8(titleId);
}

// Reads the update files of the titles on a console: each title's 000B0000
// and the Cache's TU_ files, with each one's header (a Cache update may have
// none, see TuHeaderless). With o, also those switched off: moved aside by
// this server, and in Aurora's store (Data\TitleUpdates\<console>\<Title ID>\<Content ID>\).
bool ReadConsoleTus(FtpClient& ftp, const std::set<DWORD>& titles, std::vector<TuFile>& out, std::string& error, const Options* o=NULL) {
    out.clear();
    for(std::set<DWORD>::const_iterator t=titles.begin();t!=titles.end();++t) {
        std::string folder=tu::ContentFolder(*t);
        if(!ftp.Enters(folder.c_str())) {
            if(ftp.Code()/100==5) continue;
            error=ftp.Error(); return false;
        }
        std::vector<FtpEntry> there;
        if(!ftp.List(folder.c_str(),there)) { error=ftp.Error(); return false; }
        for(size_t i=0;i<there.size();++i) {
            if(there[i].folder) continue;
            TuFile f; f.path=folder+"/"+there[i].name; f.name=there[i].name; f.size=there[i].size; f.titleId=*t;
            ReadTuHeader(ftp,f);
            out.push_back(f);
        }
    }
    if(o) {
        for(std::set<DWORD>::const_iterator t=titles.begin();t!=titles.end();++t) TuFilesIn(ftp,TuAsideFolder(*o,*t),*t,"aside",out,1);
        std::string store=o->aurora+"/Data/TitleUpdates";
        std::vector<FtpEntry> devices;
        if(ftp.Enters(store.c_str()) && ftp.List(store.c_str(),devices))
            for(size_t d=0;d<devices.size();++d) {
                if(!devices[d].folder) continue;
                std::string device=store+"/"+devices[d].name;
                std::vector<FtpEntry> games;
                if(!ftp.Enters(device.c_str()) || !ftp.List(device.c_str(),games)) continue;
                for(size_t g=0;g<games.size();++g) {
                    bool ok=false;
                    DWORD titleId=games[g].folder ? DWORD(strtoul(games[g].name.c_str(),NULL,16)) : 0;
                    ok=titleId && titles.count(titleId);
                    if(ok) TuFilesIn(ftp,device+"/"+games[g].name,titleId,"aurora",out,1);
                }
            }
    }
    std::vector<FtpEntry> cache;
    if(ftp.Enters(tu::CacheFolder) && ftp.List(tu::CacheFolder,cache))
        for(size_t i=0;i<cache.size();++i) {
            if(cache[i].folder || cache[i].name.compare(0,3,"TU_")) continue;
            TuFile f; f.path=std::string(tu::CacheFolder)+"/"+cache[i].name; f.name=cache[i].name; f.size=cache[i].size;
            ReadTuHeader(ftp,f);
            out.push_back(f);
        }
    return true;
}

// The Title IDs of the games here, for a check of a console's updates.
std::set<DWORD> LibraryTitles() {
    std::set<DWORD> titles;
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i) if(GamesList[i].titleId && GamesList[i].mediaId) titles.insert(GamesList[i].titleId);
    return titles;
}

void CheckTus(std::shared_ptr<ContentCopy> job) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    std::set<DWORD> titles=LibraryTitles();
    { std::lock_guard<std::mutex> hold(CopyLock); c.files=int(titles.size()); }
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    std::vector<TuFile> files;
    std::string error;
    bool ok=OpenFor(c,ftp,console) && ReadConsoleTus(ftp,titles,files,error,&o);
    ftp.Close();
    {
        std::lock_guard<std::mutex> hold(TuLock);
        ConsoleTus& t=TuConsoles[c.address];
        if(ok) { t.files=files; t.checkedAt=(long long)time(NULL); t.error.clear(); t.titles=titles; TuConsoleToDisk(o,c.address,t); }
        else if(c.state=="copying") t.error=error;
        ++TuVersion;
    }
    if(!ok) { if(c.state=="copying") EndCopy(c,console,"failed",error); return; }
    Log("Xbox %s: it has %d title update file(s) for the games here.",c.console.c_str(),int(files.size()));
    std::lock_guard<std::mutex> hold(CopyLock);
    c.state="done"; c.endedAt=(long long)time(NULL); c.done=c.total; c.file=c.files;
}

bool QueueTuCheck(DWORD at, std::string& error, bool quiet=false) {
    std::shared_ptr<ContentCopy> job(new ContentCopy);
    job->kind="check"; job->game="Title updates"; job->label="Check its title updates"; job->quiet=quiet;
    job->run=CheckTus;
    return AddCopy(job,at,error);
}

// The names (in lower case) of the updates of titleId downloaded to this PC.
std::set<std::string> TuCachedNames(const Options& o, DWORD titleId) {
    std::set<std::string> names;
    std::string root=TuCacheFolder(o);
    if(root.empty()) return names;
    std::string folder=root+"/"+Hex8(titleId);
    std::vector<config::Entry> ids=config::Folders(folder);  // One per XboxUnity update id.
    for(size_t i=0;i<ids.size();++i) {
        std::vector<config::Entry> files=config::Files(folder+"/"+ids[i].name);
        for(size_t k=0;k<files.size();++k) if(!files[k].name.empty() && files[k].name[0]!='.') names.insert(Lower(tu::FatxName(files[k].name)));
    }
    return names;
}

// Moves the updates of the disc the console loads (but keep) aside, each to
// <NetISO folder>\NetDisc360\Title updates\<Title ID>\<its Content ID>\, so
// two of the same name don't meet. A Cache update counts when its header
// says it's the disc's, or without one, when it was downloaded here for the game.
void MoveTusAside(FtpClient& ftp, const Options& o, ContentCopy& c, DWORD titleId, DWORD mediaId, const std::string& keep, std::vector<std::string>& moved) {
    std::vector<TuFile> files;
    std::set<DWORD> one; one.insert(titleId);
    std::string error;
    if(!ReadConsoleTus(ftp,one,files,error)) { Log("Xbox %s: couldn't read its title updates (%s).",c.console.c_str(),error.c_str()); return; }
    std::set<std::string> cached=TuCachedNames(o,titleId);
    std::string backup=TuAsideFolder(o,titleId);
    for(size_t i=0;i<files.size();++i) {
        const TuFile& f=files[i];
        if(!_stricmp(f.path.c_str(),keep.c_str())) continue;
        bool cache=TuHeaderless(f);
        if(cache ? !cached.count(Lower(f.name)) : (f.titleId!=titleId || (f.mediaId && f.mediaId!=mediaId))) continue;
        // A Cache update has no Content ID: its folder is named by its name and size, short enough for FATX.
        std::string key=Lower(f.name)+"-"+std::to_string(f.size);
        std::string to=backup+"/"+(f.contentId.empty() ? "cache-"+tu::Sha1Hex(key.data(),key.size()).substr(0,16)+"-"+std::to_string(f.size) : f.contentId)+"/"+f.name;
        std::string why;
        if(RemoteSize(ftp,to)>=0) to=backup+"/"+tu::FatxName(f.contentId.substr(0,8)+"-"+std::to_string((long long)time(NULL)))+"/"+f.name;  // That one's there already.
        if(!MakeFolders(ftp,to,FtpDrive(to).size(),why) || !ftp.Rename(f.path.c_str(),to.c_str())) {
            Log("Xbox %s: couldn't move the update %s out of the way (%s); it stays.",c.console.c_str(),f.path.c_str(),why.empty() ? ftp.Error() : why.c_str());
            continue;
        }
        Log("Xbox %s: moved the update %s to %s.",c.console.c_str(),f.path.c_str(),to.c_str());
        moved.push_back(f.name);
    }
}

// What the console has of titleId's updates now, into TuConsoles.
void RefreshTus(FtpClient& ftp, const Options& o, DWORD address, DWORD titleId) {
    std::vector<TuFile> files;
    std::set<DWORD> one; one.insert(titleId);
    std::string error;
    if(!ReadConsoleTus(ftp,one,files,error,&o)) return;
    std::lock_guard<std::mutex> hold(TuLock);
    ConsoleTus& t=TuConsoles[address];
    std::vector<TuFile> kept;
    for(size_t i=0;i<t.files.size();++i) if(t.files[i].titleId!=titleId && t.files[i].path.compare(0,strlen(tu::CacheFolder),tu::CacheFolder)) kept.push_back(t.files[i]);
    for(size_t i=0;i<files.size();++i) if(files[i].titleId==titleId || !files[i].path.compare(0,strlen(tu::CacheFolder),tu::CacheFolder)) kept.push_back(files[i]);
    t.files.swap(kept);
    if(!t.checkedAt) t.checkedAt=(long long)time(NULL);
    TuConsoleToDisk(o,address,t);
    ++TuVersion;
}

// Aurora's own list of the updates it has on, kept like the dashboard's
// choices (see TitleUpdateScript): what each console's script still has to
// do, by (Title ID << 32 | Media ID), and the number in its done file's name.
// Aurora reads that list once as it starts, before its scripts run, so a
// change the script makes is used from the start after: restartAfter, when
// the console still needs that second start (done: the script's done file).
struct TuAuroraState {
    std::map<unsigned long long,AuroraTu> wants; long long seq; bool restartAfter; std::string done;
    TuAuroraState() : seq(0), restartAfter(false) {}
};
std::map<DWORD,TuAuroraState> TuAurora;
const char TuAuroraDone[] = "tu-aurora-";

// Aurora's store folder for this console's updates: Data\TitleUpdates\<its
// drive's ID>, the one (if there are several) that has titleId's; "" if none.
std::string TuAuroraDevice(FtpClient& ftp, const Options& o, DWORD titleId) {
    std::string store=o.aurora+"/Data/TitleUpdates";
    std::vector<FtpEntry> devices;
    if(!ftp.Enters(store.c_str()) || !ftp.List(store.c_str(),devices)) return std::string();
    std::string first;
    for(size_t d=0;d<devices.size();++d) {
        const std::string& name=devices[d].name;
        if(!devices[d].folder || name.size()!=40 || name.find_first_not_of("0123456789ABCDEFabcdef")!=std::string::npos) continue;
        if(first.empty()) first=name;
        if(ftp.Enters((store+"/"+name+"/"+Hex8(titleId)).c_str())) return name;
    }
    return first;
}

// After Aurora was restarted: true once it's back, its web server answering
// (it starts after Aurora's plugins). Nothing is sent for the first 25 s,
// while Aurora builds its list and loads its plugins.
bool WaitForAurora(DWORD address, const Options& o) {
    Sleep(25000);
    for(int tries=0;tries<20;++tries) {
        AuroraWeb aurora(address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,5);
        std::string path;
        if(aurora.Title(path)) return true;
        Sleep(5000);
    }
    return false;
}

// Makes Aurora have on (in its own list) the update now live at live, or
// none (on NULL), so it keeps that when it starts the game: a script Aurora
// runs as it starts (see TitleUpdateScript), and Aurora restarted when it's
// on screen and the settings allow. An update Aurora hasn't got gets a copy
// in its store. ftp is open, and closed here. What happened, for the job's note.
std::string TuInAurora(FtpClient& ftp, const Options& o, ContentCopy& c, const Console* console, DWORD titleId, DWORD mediaId,
                       const TuFile* on, const std::string& live, const std::vector<unsigned char>* bytes) {
    std::string game=c.game;
    AuroraTu want;
    want.titleId=titleId; want.mediaId=mediaId;
    bool cache=on && on->contentId.empty();
    if(on && !cache) {
        for(size_t i=0;i<on->contentId.size();++i) want.hash+=char(toupper((unsigned char)on->contentId[i]));
        want.name=on->displayName.empty() ? on->name : on->displayName; want.file=on->name;
        want.base=on->version;
        std::vector<tu::Offer> offers;
        { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(titleId); if(t!=TuInfo.end()) offers=t->second.offers; }
        int number=TuNumber(*on,TuOfferOf(o,titleId,*on,offers),offers);
        want.version=number>int(on->version) ? unsigned(number) : on->version+1;
        char size[32]; _snprintf_s(size,sizeof(size),_TRUNCATE,"%.1f MB",on->size/1048576.0);
        want.size=size;
        want.device=TuAuroraDevice(ftp,o,titleId);
        if(!want.device.empty()) {
            std::string folder=o.aurora+"/Data/TitleUpdates/"+want.device+"/"+Hex8(titleId)+"/"+want.hash, store=folder+"/"+on->name, why;
            bool there=RemoteSize(ftp,store)==(long long)on->size;
            if(!there) {
                // Aurora copies its store's file in place when it starts the game: one there, then.
                std::vector<unsigned char> data;
                if(bytes) data=*bytes;
                else if(!ftp.Retrieve(live.c_str(),data,size_t(1)<<30)) data.clear();
                there=data.size()==on->size && MakeFolders(ftp,store,o.aurora.size(),why) && ftp.Store(store.c_str(),data.data(),data.size());
                if(there) Log("Xbox %s: put a copy of %s in Aurora's store, at %s.",c.console.c_str(),live.c_str(),store.c_str());
                else Log("Xbox %s: couldn't put a copy of %s in Aurora's store (%s).",c.console.c_str(),live.c_str(),why.empty() ? ftp.Error() : why.c_str());
            }
            if(there) {
                want.backupPath="Game:\\Data\\TitleUpdates\\"+want.device+"\\"+Hex8(titleId)+"\\"+want.hash+"\\"+on->name;
                // Where the console reads it (tu::LivePath): a TU_ file in the
                // Cache, a tu file in the game's 000B0000; Aurora puts it there.
                want.livePath=on->name.compare(0,3,"TU_") ? "\\Content\\0000000000000000\\"+Hex8(titleId)+"\\000B0000\\" : std::string("\\Cache\\");
            }
        }
    }
    std::string helper=XboxAppFolder(o);
    EnsureFolder(ftp,helper);
    std::vector<FtpEntry> files;
    ftp.List(helper.c_str(),files);
    std::string done;
    std::vector<AuroraTu> wants;
    {
        std::lock_guard<std::mutex> hold(TuLock);
        TuAuroraState& a=TuAurora[c.address];
        // The last script ran: what it had is done.
        std::string last=TuAuroraDone+std::to_string(a.seq)+".txt";
        for(size_t i=0;i<files.size();++i) if(a.seq && !_stricmp(files[i].name.c_str(),last.c_str())) a.wants.clear();
        a.wants[((unsigned long long)titleId<<32)|mediaId]=want;
        a.seq=std::max(a.seq+1,(long long)time(NULL));
        done=helper+"/"+TuAuroraDone+std::to_string(a.seq)+".txt";
        a.done=done; a.restartAfter=true;  // Until the job restarts Aurora after the script ran.
        for(std::map<unsigned long long,AuroraTu>::const_iterator w=a.wants.begin();w!=a.wants.end();++w) wants.push_back(w->second);
    }
    for(size_t i=0;i<files.size();++i)
        if(!files[i].folder && !_strnicmp(files[i].name.c_str(),TuAuroraDone,strlen(TuAuroraDone))) ftp.Delete((helper+"/"+files[i].name).c_str());
    std::string text=TitleUpdateScript(wants,done), path=o.aurora+TitleUpdateScriptPath;
    const std::string script=TitleUpdateScriptPath;
    for(size_t at=1;(at=script.find('/',at))!=std::string::npos;++at) EnsureFolder(ftp,o.aurora+script.substr(0,at));
    if(RefreshRemote(ftp,path,std::vector<unsigned char>(text.begin(),text.end()))<0) {
        std::string why=ftp.Error();
        ftp.Close();
        Log("Xbox %s: couldn't write %s: %s",c.console.c_str(),path.c_str(),why.c_str());
        return "Aurora's own list wasn't changed (its script couldn't be written), so Aurora may switch it back when it starts "+game+".";
    }
    std::string what=want.hash.empty() ? "no update of "+game : c.label+" of "+game;
    Log("Xbox %s: wrote %s, so Aurora has %s on as it starts.",c.console.c_str(),path.c_str(),what.c_str());
    ftp.Close();
    // Aurora uses the change from its second start from now: the first runs
    // the script, after Aurora read its list.
    std::string twice="Restart Aurora twice before you start "+game+": the first time Aurora takes this, and it uses it from the second. Otherwise Aurora switches it back when it starts the game.";
    if(!o.restartAurora || !console) return twice;
    std::string later="When Aurora is on screen again, NetDisc360 restarts it twice so it takes this; don't start "+game+" before that, or Aurora switches it back.";
    if(!RestartAurora(*console,o,"so it takes the title update")) return later;
    // Nothing goes to the console while Aurora starts (COD hung once loading
    // its plugins while this read its FTP): only once it's up, the script's
    // done file, which says what it did.
    if(!WaitForAurora(c.address,o)) return "Aurora didn't come back after its restart; check the console, then Aurora's title updates for "+game+".";
    std::string result;
    for(int tries=0;tries<5 && result.empty() && !c.stop;++tries) {
        if(tries) Sleep(3000);
        FtpClient check(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        if(!check.Open()) continue;
        std::vector<unsigned char> answer;
        if(RemoteSize(check,done)>=0 && check.Retrieve(done.c_str(),answer,4096)) result.assign(answer.begin(),answer.end());
        check.Close();
    }
    if(result.empty()) return "Aurora restarted, but its script didn't say it switched it; check Aurora's title updates for "+game+" before you start it.";
    bool again=false;
    for(int tries=0;tries<3 && !again;++tries) {
        if(tries) Sleep(5000);
        again=RestartAurora(*console,o,"so it uses its new title update list");
    }
    if(again) WaitForAurora(c.address,o);  // The next job's FTP waits for it too.
    {
        std::lock_guard<std::mutex> hold(TuLock);
        TuAuroraState& a=TuAurora[c.address];
        a.wants.clear();
        if(a.done==done) a.restartAfter=!again;
    }
    std::string pending=again ? std::string() : " Restart Aurora once before you start "+game+", so Aurora uses it.";
    char ids[32]; _snprintf_s(ids,sizeof(ids),_TRUNCATE,"%08X %08X ",titleId,mediaId);
    size_t at=result.find(ids);
    std::string said=at==std::string::npos ? std::string() : result.substr(at+strlen(ids),result.find_first_of("\r\n",at)-at-strlen(ids));
    if(said=="on") return "Aurora has it on too, so it stays when Aurora starts "+game+"."+pending;
    if(said=="off") return (cache ? "Aurora has none of its own on for "+game+" (it doesn't list this kind of update)." : std::string("Aurora has none on either."))+pending;
    if(said=="missing") return "Aurora didn't take it on its list; switch it on in Aurora's title updates for "+game+", or Aurora removes it when it starts the game.";
    return "Aurora couldn't change its list ("+(said.empty() ? std::string("no answer for this game") : said)+"); check Aurora's title updates for "+game+".";
}

// After a push: a console whose Aurora ran the title update script (its
// done file is there) but hasn't started since gets that second start, so it
// uses the new list (see TuAuroraState), when it's on screen.
bool TuAuroraFollowUp(const Console& console, FtpClient& ftp, const Options& o) {
    std::string done;
    {
        std::lock_guard<std::mutex> hold(TuLock);
        std::map<DWORD,TuAuroraState>::const_iterator a=TuAurora.find(console.address);
        if(a==TuAurora.end() || !a->second.restartAfter || a->second.done.empty()) return false;
        done=a->second.done;
    }
    if(!o.restartAurora || RemoteSize(ftp,done)<0) return false;  // Aurora hasn't run it yet.
    if(!RestartAurora(console,o,"so it uses its new title update list")) return false;
    std::lock_guard<std::mutex> hold(TuLock);
    TuAuroraState& a=TuAurora[console.address];
    if(a.done==done) { a.restartAfter=false; a.wants.clear(); }
    return true;
}

// The update on the console, made the one it uses: older updates of the
// same disc (by their headers) are moved to the backup folder first.
void PutTu(std::shared_ptr<ContentCopy> job, DWORD titleId, DWORD mediaId, tu::Offer offer) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    std::string path, name, error;
    { std::lock_guard<std::mutex> hold(CopyLock); c.phase="download"; c.total=offer.size; c.done=0; c.copied=0; c.began=Now(); }
    if(!FetchTu(o,titleId,offer,path,name,error,[&](U64 done, U64 total) {
            std::lock_guard<std::mutex> hold(CopyLock);
            if(total) c.total=total;
            c.done=c.copied=std::min(done,c.total ? c.total : done);
        })) {
        EndCopy(c,console,"failed","Couldn't download "+offer.name+": "+error); return;
    }
    if(c.stop) { EndCopy(c,console,"stopped",""); return; }
    std::string data;
    if(!config::ReadFile(path,data,size_t(1)<<30)) { EndCopy(c,console,"failed","Couldn't read "+path+"."); return; }
    std::string remote=tu::ConsolePath(titleId,name);
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.phase="send"; c.total=data.size(); c.done=0; c.copied=0; c.files=1; c.file=1; c.current=name; c.folder=remote.substr(0,remote.find_last_of('/')); c.began=Now();
    }
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    if(!MakeFolders(ftp,remote,strlen("/Hdd1")-1,error)) { EndCopy(c,console,"failed",error); return; }
    // Older updates of this disc, out of the way, unless asked to keep them.
    std::vector<std::string> moved;
    if(!c.key.empty()) MoveTusAside(ftp,o,c,titleId,mediaId,remote,moved);
    if(RemoteSize(ftp,remote)==(long long)data.size()) {
        Log("Xbox %s: %s is there already.",c.console.c_str(),remote.c_str());
        std::lock_guard<std::mutex> hold(CopyLock);
        c.done=c.total; ++c.skipped;
    } else {
        bool ok=ftp.StoreFrom(remote.c_str(),data.size(),
            [&](U64 offset, unsigned char* bytes, DWORD length) { memcpy(bytes,data.data()+size_t(offset),length); return true; },
            [&](U64 sent) {
                std::lock_guard<std::mutex> hold(CopyLock);
                c.copied=sent; c.done=sent;
                return !c.stop.load();
            });
        if(!ok) {
            std::string why=ftp.Error();
            if(!ftp.Delete(remote.c_str()) && !ftp.Missing()) Log("Xbox %s: couldn't delete the part of %s that was sent: %s",c.console.c_str(),remote.c_str(),ftp.Error());
            if(c.stop) EndCopy(c,console,"stopped","");
            else EndCopy(c,console,"failed","Sending "+remote+" stopped: "+why);
            return;
        }
        Log("Xbox %s: put %s for %s on it, at %s.",c.console.c_str(),c.label.c_str(),c.game.c_str(),remote.c_str());
    }
    { std::lock_guard<std::mutex> hold(CopyLock); c.phase="aurora"; c.done=c.total; }  // Switched on in Aurora's list next (it may restart).
    RefreshTus(ftp,o,c.address,titleId);
    TuFile put; put.path=remote; put.name=name; put.size=data.size(); put.titleId=titleId;
    tu::PackageHeader header;
    if(tu::ReadPackageHeader(reinterpret_cast<const unsigned char*>(data.data()),data.size(),header)) {
        put.mediaId=header.mediaId; put.displayName=header.displayName; put.contentId=header.contentId; put.version=header.version;
    }
    std::vector<unsigned char> bytes(data.begin(),data.end());
    std::string aurora=TuInAurora(ftp,o,c,console,titleId,mediaId,&put,remote,&bytes);
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.note=moved.empty() ? aurora : "Moved the older "+std::string(moved.size()==1 ? "update" : "updates")+" to "+XboxAppFolder(o)+"/"+TuBackupFolder+". "+aurora;
    }
    EndCopy(c,console,"done","");
}

// Puts an update the console has switched off back where it loads it: one
// moved aside is moved back, one in Aurora's store is copied (Aurora's stays).
// The game's other updates are moved aside first.
void UseTu(std::shared_ptr<ContentCopy> job, DWORD titleId, DWORD mediaId, TuFile from) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    std::string remote=tu::ConsolePath(titleId,from.name), error;
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.phase="send"; c.total=from.size; c.done=0; c.files=1; c.file=1; c.current=from.name; c.folder=remote.substr(0,remote.find_last_of('/')); c.began=Now();
    }
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    if(!MakeFolders(ftp,remote,strlen("/Hdd1")-1,error)) { EndCopy(c,console,"failed",error); return; }
    std::vector<unsigned char> data;
    if(from.where=="aurora" && !ftp.Retrieve(from.path.c_str(),data,size_t(1)<<30)) { EndCopy(c,console,"failed","Couldn't read "+from.path+": "+ftp.Error()); return; }
    if(from.where=="aurora" && data.size()!=from.size) { EndCopy(c,console,"failed","Got "+std::to_string(data.size())+" bytes of "+from.path+", not "+std::to_string(from.size)+"."); return; }
    std::vector<std::string> moved;
    MoveTusAside(ftp,o,c,titleId,mediaId,from.where=="aside" ? from.path : remote,moved);
    if(RemoteSize(ftp,remote)==(long long)from.size) {
        Log("Xbox %s: %s is there already.",c.console.c_str(),remote.c_str());
        std::lock_guard<std::mutex> hold(CopyLock);
        ++c.skipped;
    } else if(from.where=="aside") {
        if(!ftp.Rename(from.path.c_str(),remote.c_str())) { EndCopy(c,console,"failed","Couldn't move "+from.path+" back: "+ftp.Error()); return; }
        Log("Xbox %s: moved %s back to %s.",c.console.c_str(),from.path.c_str(),remote.c_str());
    } else {
        bool ok=ftp.StoreFrom(remote.c_str(),data.size(),
            [&](U64 offset, unsigned char* bytes, DWORD length) { memcpy(bytes,data.data()+size_t(offset),length); return true; },
            [&](U64 sent) { std::lock_guard<std::mutex> hold(CopyLock); c.done=sent; return !c.stop.load(); });
        if(!ok) {
            std::string why=ftp.Error();
            if(!ftp.Delete(remote.c_str()) && !ftp.Missing()) Log("Xbox %s: couldn't delete the part of %s that was sent: %s",c.console.c_str(),remote.c_str(),ftp.Error());
            if(c.stop) EndCopy(c,console,"stopped",""); else EndCopy(c,console,"failed","Sending "+remote+" stopped: "+why);
            return;
        }
        Log("Xbox %s: copied %s from Aurora's store to %s.",c.console.c_str(),from.path.c_str(),remote.c_str());
    }
    { std::lock_guard<std::mutex> hold(CopyLock); c.done=c.total; c.phase="aurora"; }
    RefreshTus(ftp,o,c.address,titleId);
    std::string aurora=TuInAurora(ftp,o,c,console,titleId,mediaId,&from,remote,from.where=="aurora" ? &data : NULL);
    { std::lock_guard<std::mutex> hold(CopyLock); c.note=aurora; }
    EndCopy(c,console,"done","");
}

// Moves the game's updates aside, so it starts without one.
void OffTu(std::shared_ptr<ContentCopy> job, DWORD titleId, DWORD mediaId) {
    ContentCopy& c=*job;
    Options o=Current();
    const Console* console=ConsoleIfKnown(c.address);
    FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),30);
    if(!OpenFor(c,ftp,console)) return;
    std::vector<std::string> moved;
    MoveTusAside(ftp,o,c,titleId,mediaId,std::string(),moved);
    RefreshTus(ftp,o,c.address,titleId);
    std::string aurora=TuInAurora(ftp,o,c,console,titleId,mediaId,NULL,std::string(),NULL);
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        c.done=c.total; c.skipped=moved.empty() ? 1 : 0;
        c.note=(moved.empty() ? std::string("It had no update of it on.") : "Moved "+std::to_string(moved.size())+" to "+XboxAppFolder(o)+"/"+TuBackupFolder+".")+" "+aurora;
    }
    EndCopy(c,console,"done","");
}

// The listed game called name: its Title ID and Media ID; false if it's not one with updates.
bool TuGame(const std::string& name, IsoFile& game, std::string& error) {
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i)
        if(config::ToUtf8(WithoutIso(GamesList[i].name))==name) {
            game=GamesList[i];
            if(!game.titleId || !game.mediaId) { error=name+" isn't an Xbox 360 game, so it has no title updates."; return false; }
            return true;
        }
    error="There's no game called "+name+" here.";
    return false;
}

// Whether the console has the game: a tile of it, or it installed.
bool ConsoleHasGame(const Console& c, const IsoFile& g) {
    std::lock_guard<std::mutex> hold(ConsoleLock);
    if(c.tiles.count(Lower(g.name)) || c.godTiles.count(Lower(g.name))) return true;
    for(size_t i=0;i<c.installed.size();++i) if(c.installed[i].titleId==g.titleId) return true;
    return false;
}

// Whether a console's file f is XboxUnity's update u of the disc (titleId, mediaId).
bool TuFileIs(const TuFile& f, const tu::Offer& u, DWORD titleId, DWORD mediaId, const Options& o) {
    bool cache=TuHeaderless(f);
    if(!cache && (f.titleId!=titleId || (f.mediaId && f.mediaId!=mediaId))) return false;
    std::string path, name;
    return (!f.contentId.empty() && f.contentId==u.hash) || (u.size && tu::SameSize(f.size,u.size) && !cache) ||
           (TuCached(o,titleId,u.id,path,name) && !_stricmp(tu::FatxName(name).c_str(),f.name.c_str()));
}

// Which of offers (newest first) a console's files are: the index of the
// newest it has, or -1; other: it has an update of the disc that isn't one of them.
int TuOnConsole(const ConsoleTus& t, DWORD titleId, DWORD mediaId, const std::vector<tu::Offer>& offers, const Options& o, bool& other) {
    other=false;
    int best=-1;
    for(size_t i=0;i<t.files.size();++i) {
        const TuFile& f=t.files[i];
        if(f.where!="live") continue;  // Switched off.
        bool cache=TuHeaderless(f);
        if(!cache && (f.titleId!=titleId || (f.mediaId && f.mediaId!=mediaId))) continue;
        bool known=false;
        for(size_t k=0;k<offers.size();++k) {
            if(!TuFileIs(f,offers[k],titleId,mediaId,o)) continue;
            known=true;
            if(best<0 || int(k)<best) best=int(k);
        }
        if(!known && !cache) other=true;
    }
    return best;
}

// Where a console stands with a disc's updates, by its last check: has (see
// TuOnConsole), newestOff: XboxUnity's newest is on it but switched off
// (moved aside, or only in Aurora's store), and behind: the newest is out
// and not on it at all. A console whose newest was switched off, by hand
// or in Aurora, isn't behind: that was someone's choice. Nor is one that
// has only an update XboxUnity doesn't list on.
struct TuStanding {
    int has; bool other, newestOff, behind;
    TuStanding() : has(-1), other(false), newestOff(false), behind(false) {}
};
TuStanding TuStandingOf(const ConsoleTus& t, DWORD titleId, DWORD mediaId, const std::vector<tu::Offer>& offers, const Options& o) {
    TuStanding s;
    if(!t.checkedAt || offers.empty()) return s;
    s.has=TuOnConsole(t,titleId,mediaId,offers,o,s.other);
    for(size_t i=0;i<t.files.size() && s.has!=0 && !s.newestOff;++i)
        s.newestOff=t.files[i].where!="live" && TuFileIs(t.files[i],offers[0],titleId,mediaId,o);
    s.behind=s.has!=0 && !s.newestOff && !(s.other && s.has<0);
    return s;
}

void TuOfferJson(web::Json& j, const tu::Offer& u, DWORD titleId, const Options& o) {
    std::string path, name;
    bool here=TuCached(o,titleId,u.id,path,name);
    j.Open('{').Set("id",u.id).Set("name",u.name).Set("version",u.version).Set("size",(unsigned long long)u.size).Set("uploaded",u.uploaded)
     .Set("mediaId",u.mediaId).Set("onPc",here).Set("file",here ? name : std::string()).Close('}');
}

// GET /api/titleupdates?game=: XboxUnity's updates for the game's disc, and
// what each console has of them (as last checked).
void TitleUpdates(const std::string& name, bool refresh, web::Reply& out) {
    IsoFile g;
    std::string error;
    if(!TuGame(name,g,error)) { out.Error(404,error); return; }
    std::vector<tu::Offer> all;
    bool looked=LookupTus(g.titleId,refresh,all,error);
    std::vector<tu::Offer> offers=tu::ForMedia(all,g.mediaId);
    Options o=Current();
    // When the list was got (time()), and why asking XboxUnity since failed,
    // so the page can say it's going by a list from some days ago.
    long long checked=0;
    std::string failed;
    {
        std::lock_guard<std::mutex> hold(TuLock);
        std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(g.titleId);
        if(t!=TuInfo.end() && t->second.fetchedAt) {
            checked=t->second.fetchedAt;
            if(t->second.failedAt>=t->second.fetchedAt) failed=t->second.error;
        }
    }
    web::Json j;
    j.Open('{').Set("game",name).Set("titleId",Hex8(g.titleId)).Set("mediaId",Hex8(g.mediaId)).Set("error",looked ? std::string() : error);
    j.Set("listChecked",checked).Set("listError",failed);
    j.Set("otherDiscs",int(all.size()-offers.size()));
    j.Key("offers").Open('[');
    for(size_t i=0;i<offers.size();++i) TuOfferJson(j,offers[i],g.titleId,o);
    j.Close(']').Key("consoles").Open('[');
    std::vector<Console*> consoles=AllConsoles();
    for(size_t i=0;i<consoles.size();++i) {
        const Console& c=*consoles[i];
        ConsoleTus t;
        { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,ConsoleTus>::const_iterator f=TuConsoles.find(c.address); if(f!=TuConsoles.end()) t=f->second; }
        bool other=false;
        int has=t.checkedAt ? TuOnConsole(t,g.titleId,g.mediaId,offers,o,other) : -1;
        j.Open('{').Set("address",std::string(c.text)).Set("hasGame",ConsoleHasGame(c,g)).Set("checked",t.checkedAt).Set("checkError",t.error);
        j.Set("has",has>=0 ? offers[size_t(has)].id : std::string()).Set("hasName",has>=0 ? offers[size_t(has)].name : std::string()).Set("other",other);
        j.Key("files").Open('[');
        for(size_t k=0;k<t.files.size();++k) {
            const TuFile& f=t.files[k];
            bool cache=TuHeaderless(f);
            if(!cache && f.titleId!=g.titleId) continue;
            // A Cache update without a header: only one downloaded here is known to be this game's.
            int offer=TuOfferOf(o,g.titleId,f,offers);
            if(cache && offer<0) continue;
            if(!cache && f.mediaId && f.mediaId!=g.mediaId) continue;  // Another version of the game's.
            j.Open('{').Set("path",f.path).Set("name",f.name).Set("size",(unsigned long long)f.size).Set("title",f.displayName).Set("mediaId",f.mediaId ? Hex8(f.mediaId) : std::string());
            j.Set("where",f.where).Set("on",f.where=="live").Set("version",TuNumber(f,offer,offers)).Set("contentId",f.contentId).Set("offer",offer>=0 ? offers[size_t(offer)].id : std::string()).Close('}');
        }
        j.Close(']').Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// Queues an update for a console; replace: older ones of the disc move out of the way.
bool QueueTu(const IsoFile& g, const tu::Offer& offer, DWORD at, bool replace, std::string& error, bool quiet=false) {
    std::shared_ptr<ContentCopy> job(new ContentCopy);
    job->quiet=quiet;
    job->kind="update"; job->game=config::ToUtf8(WithoutIso(g.name)); job->disc=job->game;
    job->label=offer.version>0 ? "Title update "+std::to_string(offer.version) : offer.name; job->key=replace ? offer.id : std::string();
    job->total=offer.size; job->files=1;
    DWORD titleId=g.titleId, mediaId=g.mediaId;
    job->run=[titleId,mediaId,offer](std::shared_ptr<ContentCopy> j) { PutTu(j,titleId,mediaId,offer); };
    if(!AddCopy(job,at,error)) return false;
    Log("Xbox %s: queued %s for %s (XboxUnity %s).",job->console.c_str(),job->label.c_str(),job->game.c_str(),offer.id.c_str());
    return true;
}

// POST /api/titleupdates/use {game, address, path}: the switched-off update at
// path (as the console's last check listed it) made the one the game uses.
// POST /api/titleupdates/off {game, address}: none of the game's updates on.
bool SwitchTitleUpdate(const web::Value& body, bool off, std::string& error) {
    std::string name, address, path;
    Text(body,"game",name); Text(body,"address",address); Text(body,"path",path);
    IsoFile g;
    DWORD at=INADDR_NONE;
    if(!TuGame(name,g,error) || !CopyTarget(address,at,error)) return false;
    std::shared_ptr<ContentCopy> job(new ContentCopy);
    job->game=config::ToUtf8(WithoutIso(g.name)); job->disc=job->game; job->files=1;
    DWORD titleId=g.titleId, mediaId=g.mediaId;
    if(off) {
        job->kind="tuoff"; job->label="Title updates off";
        job->run=[titleId,mediaId](std::shared_ptr<ContentCopy> j) { OffTu(j,titleId,mediaId); };
    } else {
        TuFile from;
        bool found=false;
        {
            std::lock_guard<std::mutex> hold(TuLock);
            std::map<DWORD,ConsoleTus>::const_iterator t=TuConsoles.find(at);
            if(t!=TuConsoles.end())
                for(size_t i=0;i<t->second.files.size() && !found;++i) {
                    const TuFile& f=t->second.files[i];
                    if(f.path==path && f.where!="live" && f.titleId==titleId && (!f.mediaId || f.mediaId==mediaId)) { from=f; found=true; }
                }
        }
        if(!found) { error="The console's last check has no switched-off update of "+name+" at "+path+"; check it again."; return false; }
        std::vector<tu::Offer> offers;
        { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(titleId); if(t!=TuInfo.end()) offers=t->second.offers; }
        int number=TuNumber(from,TuOfferOf(Current(),titleId,from,offers),offers);
        job->kind="update"; job->label=number ? "Title update "+std::to_string(number) : from.name; job->total=from.size;
        job->run=[titleId,mediaId,from](std::shared_ptr<ContentCopy> j) { UseTu(j,titleId,mediaId,from); };
    }
    if(!AddCopy(job,at,error)) return false;
    Log("Xbox %s: queued %s for %s.",job->console.c_str(),off ? "title updates off" : job->label.c_str(),job->game.c_str());
    return true;
}

// POST /api/titleupdates/install {game, id (default: the newest), address
// (or all: each console with the game; behind: each console behind with it,
// see TuStanding), keep (leave older ones where they are)} or {everything:
// true}: the newest of every game to each console behind with it, by the
// last checks.
bool InstallTitleUpdates(const web::Value& body, std::string& error, int& queued) {
    queued=0;
    Options o=Current();
    const web::Value* flag=body.Get("everything");
    bool everything=flag && flag->type==web::Value::Bool && flag->boolean;
    flag=body.Get("keep");
    bool replace=!(flag && flag->type==web::Value::Bool && flag->boolean);
    flag=body.Get("behind");
    bool behind=everything || (flag && flag->type==web::Value::Bool && flag->boolean);
    flag=body.Get("all");
    bool all=behind || (flag && flag->type==web::Value::Bool && flag->boolean);
    std::string name, id, address;
    Text(body,"game",name); Text(body,"id",id); Text(body,"address",address);
    std::vector<IsoFile> games;
    if(everything) {
        std::lock_guard<std::mutex> hold(GamesListLock);
        std::set<std::pair<DWORD,DWORD> > seen;
        for(size_t i=0;i<GamesList.size();++i)
            if(GamesList[i].titleId && GamesList[i].mediaId && seen.insert(std::make_pair(GamesList[i].titleId,GamesList[i].mediaId)).second) games.push_back(GamesList[i]);
    } else {
        IsoFile g;
        if(!TuGame(name,g,error)) return false;
        games.push_back(g);
    }
    std::vector<Console*> consoles=AllConsoles();
    std::string why;
    for(size_t i=0;i<games.size();++i) {
        const IsoFile& g=games[i];
        std::vector<tu::Offer> offers;
        if(everything) {
            std::lock_guard<std::mutex> hold(TuLock);
            std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(g.titleId);
            if(t==TuInfo.end()) continue;  // Not looked up: the scan does that first.
            offers=tu::ForMedia(t->second.offers,g.mediaId);
        } else {
            // XboxUnity's list as got before, while XboxUnity is down: an
            // update on this PC goes straight on, without XboxUnity.
            std::vector<tu::Offer> found;
            if(!LookupTus(g.titleId,false,found,error)) return false;
            offers=tu::ForMedia(found,g.mediaId);
        }
        if(offers.empty()) { if(!everything) { error="XboxUnity has no title update for this disc of "+name+"."; return false; } continue; }
        size_t pick=0;
        if(!id.empty() && !everything) {
            while(pick<offers.size() && offers[pick].id!=id) ++pick;
            if(pick==offers.size()) { error="XboxUnity has no such update for this disc."; return false; }
        }
        for(size_t k=0;k<consoles.size();++k) {
            const Console& c=*consoles[k];
            if(!all && address!=c.text) continue;
            if(all && (!ConsoleHasGame(c,g) || c.offline)) continue;
            if(behind) {
                ConsoleTus t;
                { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,ConsoleTus>::const_iterator f=TuConsoles.find(c.address); if(f==TuConsoles.end()) continue; t=f->second; }
                if(!TuStandingOf(t,g.titleId,g.mediaId,offers,o).behind) continue;
            }
            DWORD at=INADDR_NONE;
            std::string one;
            if(!CopyTarget(c.text,at,one) || !QueueTu(g,offers[pick],at,replace,one)) { if(why.empty()) why=one; continue; }
            ++queued;
        }
    }
    if(!queued && !everything) {
        error=!why.empty() ? why : behind ? "Every console with "+name+" has its newest title update, by the last checks."
              : all ? "No console has "+name+" (a tile of it, or it installed)." : "There's no console at "+address+".";
        return false;
    }
    if(!queued && everything && !why.empty()) { error=why; return false; }
    return true;
}

// POST /api/titleupdates/scan: looks up every game here on XboxUnity (one a
// second, those looked up lately left out), then queues a check of each
// console in Aurora.
void ScanTitleUpdates(bool force) {
    std::vector<DWORD> titles;
    { std::set<DWORD> all=LibraryTitles(); titles.assign(all.begin(),all.end()); }
    {
        std::lock_guard<std::mutex> hold(TuLock);
        TuScan.total=int(titles.size()); TuScan.done=0; TuScan.found=0;
    }
    int found=0;
    for(size_t i=0;i<titles.size();++i) {
        bool fresh;
        { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(titles[i]); fresh=t!=TuInfo.end() && t->second.fetchedAt && TuAge(t->second.fetchedAt)<TuScanFresh; }
        std::vector<tu::Offer> offers;
        std::string error;
        if(force) fresh=false;
        if(LookupTus(titles[i],force,offers,error,TuScanFresh) && !offers.empty()) ++found;
        { std::lock_guard<std::mutex> hold(TuLock); TuScan.done=int(i+1); TuScan.found=found; }
        if(!fresh) Sleep(1000);  // Gently: XboxUnity is run by volunteers.
    }
    std::vector<Console*> consoles=AllConsoles();
    for(size_t i=0;i<consoles.size();++i) {
        if(consoles[i]->offline) continue;
        std::string error;
        QueueTuCheck(consoles[i]->address,error);
    }
    Log("Looked up %d game(s) on XboxUnity: %d have title updates.",int(titles.size()),found);
    std::lock_guard<std::mutex> hold(TuLock);
    TuScan.running=false; TuScan.endedAt=(long long)time(NULL);
}

// force: every game is asked for anew (Forget and look up again); else those looked up in the last 6 h are left out.
bool StartTuScan(std::string& error, bool force=false) {
    std::lock_guard<std::mutex> hold(TuLock);
    if(TuScan.running) { error="It's looking already."; return false; }
    TuScan=TuScanState();
    TuScan.running=true; TuScan.startedAt=(long long)time(NULL);
    std::thread(ScanTitleUpdates,force).detach();
    return true;
}

// Title updates looked for by themselves (settings: tuAuto). Once the
// folders were read, what was kept of XboxUnity's answers is loaded, so the
// Games page shows what's newer right after a start. From tuAutoDelay
// seconds after the start, each game here is looked up on XboxUnity when
// its answer is a day old (a new game at once; gently, one a second, like
// the scan), and each console that's in Aurora, and answered its FTP, is
// checked when its check is a day old or games came that it wasn't checked
// for (at most once an hour). Not while a console plays, or has something
// in its queue, nor in the first two minutes after a game ended.
// A console something can be sent to by itself now: in Aurora with its FTP
// answering, not playing, nothing in its queue, no game just ended.
bool TuConsoleFree(const Console& c) {
    if(c.offline || c.ftp!=2 || !c.synced) return false;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(c.connections>0 && !c.mounted.empty() && !c.inAurora) return false;  // Playing.
    }
    long long ended=c.gameEndedAt;
    if(ended && Now()*1000-ended<120000) return false;
    {
        std::lock_guard<std::mutex> hold(CopyLock);
        for(size_t i=0;i<Copies.size();++i)
            if(Copies[i]->address==c.address && (Copies[i]->state=="queued" || Copies[i]->state=="copying")) return false;
    }
    return true;
}
bool TuConsoleDue(const Console& c, const ConsoleTus* t, const std::set<DWORD>& titles, long long now, double retry) {
    if(!TuConsoleFree(c)) return false;
    if(!t) return true;
    if(t->autoAt && now-t->autoAt<(long long)retry) return false;
    if(!t->checkedAt || now-t->checkedAt>=(long long)TuAutoEvery) return true;
    for(std::set<DWORD>::const_iterator i=titles.begin();i!=titles.end();++i) if(!t->titles.count(*i)) return true;
    return false;
}

// While XboxUnity is down (it answers with errors, or not in time), a pass
// stops at the first game it couldn't be asked for, and the rest wait for
// the next try an hour later: one wait and one line in the log an hour, not
// one for each game. That try starts after the game the pass stopped at, so
// a game XboxUnity fails for by itself doesn't keep the others from theirs.
// When the daily look-up last came due: the latest hour:00 (local time) that has passed.
long long TuLastSlot(int hour) {
    time_t now=time(NULL);
    struct tm local;
#ifdef _WIN32
    localtime_s(&local,&now);
#else
    localtime_r(&now,&local);
#endif
    local.tm_hour=hour; local.tm_min=0; local.tm_sec=0; local.tm_isdst=-1;
    time_t slot=mktime(&local);
    if(slot>now) slot-=86400;
    return (long long)slot;
}
// A list got at fetchedAt is due again: the daily hour has passed since, and
// it's half a day old at least (one looked up by hand late isn't asked for again at once).
bool TuListDue(long long fetchedAt, int hour) { return fetchedAt<TuLastSlot(hour) && TuAge(fetchedAt)>=TuAutoEvery/2; }

// The games here, one of each disc (Title ID and Media ID).
std::vector<IsoFile> TuGames() {
    std::vector<IsoFile> games;
    std::lock_guard<std::mutex> hold(GamesListLock);
    std::set<std::pair<DWORD,DWORD> > seen;
    for(size_t i=0;i<GamesList.size();++i)
        if(GamesList[i].titleId && GamesList[i].mediaId && seen.insert(std::make_pair(GamesList[i].titleId,GamesList[i].mediaId)).second) games.push_back(GamesList[i]);
    return games;
}

void TuAutoLoop() {
    std::map<std::string,double> aheadFailed;  // By update id: Now() when its download ahead last failed.
    std::map<std::string,long long> pushed;    // By console, disc and update id: time() it was last queued by itself.
    double unityDownUntil=0;  // Now(): XboxUnity isn't asked by this loop until then.
    DWORD stoppedAt=0;        // The Title ID the last pass stopped at.
    for(;;Sleep(1000)) {
        bool scanned;
        { std::lock_guard<std::mutex> hold(GamesListLock); scanned=GamesScanned; }
        if(!scanned) continue;
        Options o=Current();
        tasks::Every("tu-lookup","Look up title updates on XboxUnity",TuAutoEvery);
        tasks::Off("tu-lookup",o.tuFolder.empty() ? "Choose a title updates folder in Settings" :
                   o.tuAuto ? "" : "Off in title update settings");
        if(o.tuFolder.empty()) continue;  // Not before the folder is chosen.
        std::set<DWORD> titles=LibraryTitles();
        {
            std::lock_guard<std::mutex> hold(TuLock);
            for(std::set<DWORD>::const_iterator i=titles.begin();i!=titles.end();++i) if(TuLoaded.insert(*i).second) TuInfoFromDisk(o,*i);
            if(!TuConsolesLoaded) { TuConsolesLoaded=true; TuConsolesFromDisk(o); }
        }
        if(Now()-StartedAt<o.tuAutoDelay) continue;
        // Consoles behind get the newest by themselves (settings: tuPush), by
        // their last check: each update once a day at most, so one that
        // fails, or that someone switches back, isn't sent over and over.
        if(o.tuPush) {
            std::vector<IsoFile> games=TuGames();
            std::vector<Console*> all=AllConsoles();
            long long at=(long long)time(NULL);
            for(size_t k=0;k<all.size();++k) {
                Console& c=*all[k];
                if(!TuConsoleFree(c)) continue;
                ConsoleTus t;
                { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,ConsoleTus>::const_iterator f=TuConsoles.find(c.address); if(f==TuConsoles.end()) continue; t=f->second; }
                for(size_t i=0;i<games.size();++i) {
                    const IsoFile& g=games[i];
                    if(!ConsoleHasGame(c,g)) continue;
                    std::vector<tu::Offer> offers;
                    { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,TuTitle>::const_iterator f=TuInfo.find(g.titleId); if(f!=TuInfo.end()) offers=tu::ForMedia(f->second.offers,g.mediaId); }
                    if(offers.empty() || !TuStandingOf(t,g.titleId,g.mediaId,offers,o).behind) continue;
                    std::string key=std::string(c.text)+"/"+Hex8(g.titleId)+Hex8(g.mediaId)+"/"+offers[0].id, error;
                    std::map<std::string,long long>::const_iterator last=pushed.find(key);
                    if(last!=pushed.end() && at-last->second<(long long)TuAutoEvery) continue;
                    pushed[key]=at;
                    if(QueueTu(g,offers[0],c.address,true,error,true)) XboxLog(c,"it's behind with %s: putting its newest title update on, as set in Settings.",config::ToUtf8(WithoutIso(g.name)).c_str());
                }
            }
        }
        // Each game's newest update downloaded ahead (settings: tuAhead), so
        // putting it on a console needs no download. One that failed waits
        // like a look-up that failed.
        if(o.tuAhead && Now()>=unityDownUntil) {
            std::vector<IsoFile> games=TuGames();
            for(size_t i=0;i<games.size();++i) {
                std::vector<tu::Offer> offers;
                { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,TuTitle>::const_iterator f=TuInfo.find(games[i].titleId); if(f!=TuInfo.end()) offers=tu::ForMedia(f->second.offers,games[i].mediaId); }
                std::string path, name, error;
                if(offers.empty() || TuCached(o,games[i].titleId,offers[0].id,path,name)) continue;
                std::map<std::string,double>::const_iterator failed=aheadFailed.find(offers[0].id);
                if(failed!=aheadFailed.end() && Now()-failed->second<o.tuAutoRetry) continue;
                Options still=Current();
                if(!still.tuAhead || still.tuFolder!=o.tuFolder) break;
                if(!FetchTu(o,games[i].titleId,offers[0],path,name,error,std::function<void(U64,U64)>())) {
                    aheadFailed[offers[0].id]=Now();
                    Log("Couldn't download %s for %s ahead of time: %s",offers[0].name.c_str(),config::ToUtf8(WithoutIso(games[i].name)).c_str(),error.c_str());
                }
                Sleep(1000);  // Gently: XboxUnity is run by volunteers.
            }
        }
        if(!o.tuAuto) continue;
        // From the game after the one the last pass stopped at, round to it.
        std::vector<DWORD> order(titles.upper_bound(stoppedAt),titles.end());
        order.insert(order.end(),titles.begin(),titles.upper_bound(stoppedAt));
        for(size_t i=0;i<order.size() && Now()>=unityDownUntil;++i) {
            DWORD titleId=order[i];
            bool due;
            {
                std::lock_guard<std::mutex> hold(TuLock);
                if(TuScan.running) break;  // The scan asks for them.
                // A day after the list was got, or an hour after asking failed.
                std::map<DWORD,TuTitle>::const_iterator t=TuInfo.find(titleId);
                due=t==TuInfo.end() || (!t->second.fetchedAt && !t->second.failedAt) ||
                    (t->second.failedAt>=t->second.fetchedAt ? TuAge(t->second.failedAt)>=o.tuAutoRetry : TuListDue(t->second.fetchedAt,o.tuAutoHour));
            }
            if(!due) continue;
            if(!Current().tuAuto) break;
            std::vector<tu::Offer> offers;
            std::string error;
            tu::Failure failure=tu::Fine;
            bool found=LookupTus(titleId,true,offers,error,TuFresh,&failure);
            if(!found) Log("Couldn't look up %s's title updates on XboxUnity: %s",Hex8(titleId).c_str(),error.c_str());
            tasks::Ran("tu-lookup",found,found ? std::string() : Hex8(titleId)+": "+error,
                       found ? TuLastSlot(o.tuAutoHour)+86400 : (long long)time(NULL)+(long long)o.tuAutoRetry);
            if(failure==tu::Slow || failure==tu::ServerError) { unityDownUntil=Now()+o.tuAutoRetry; stoppedAt=titleId; }
            else Sleep(1000);  // Gently: XboxUnity is run by volunteers.
        }
        long long now=(long long)time(NULL);
        std::vector<Console*> consoles=AllConsoles();
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            ConsoleTus t;
            bool known;
            { std::lock_guard<std::mutex> hold(TuLock); std::map<DWORD,ConsoleTus>::const_iterator f=TuConsoles.find(c.address); known=f!=TuConsoles.end(); if(known) t=f->second; }
            if(!TuConsoleDue(c,known ? &t : NULL,titles,now,o.tuAutoRetry)) continue;
            std::string error;
            { std::lock_guard<std::mutex> hold(TuLock); TuConsoles[c.address].autoAt=now; }
            if(QueueTuCheck(c.address,error,true)) XboxLog(c,"checking its title updates, as it does each day.");
        }
        if(o.tuAutoDelay>=60) Sleep(59000);
    }
}

// GET /api/titleupdates/all: every game here with XboxUnity's newest update
// for its disc (by the last look-up), and whether each console has it.
void AllTitleUpdates(web::Reply& out) {
    Options o=Current();
    std::vector<IsoFile> games;
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        std::set<std::pair<DWORD,DWORD> > seen;
        for(size_t i=0;i<GamesList.size();++i)
            if(GamesList[i].titleId && GamesList[i].mediaId && seen.insert(std::make_pair(GamesList[i].titleId,GamesList[i].mediaId)).second) games.push_back(GamesList[i]);
    }
    std::vector<Console*> consoles=AllConsoles();
    std::map<DWORD,TuTitle> info;
    std::map<DWORD,ConsoleTus> checks;
    TuScanState scan;
    long long version=TuVersion;
    { std::lock_guard<std::mutex> hold(TuLock); info=TuInfo; checks=TuConsoles; scan=TuScan; }
    web::Json j;
    // The last look-up: when the newest of the games' lists was got.
    long long lookedAt=0;
    int pending=0;
    for(size_t i=0;i<games.size();++i) {
        std::map<DWORD,TuTitle>::const_iterator t=info.find(games[i].titleId);
        if(t==info.end() || !t->second.fetchedAt) ++pending;
        else lookedAt=std::max(lookedAt,t->second.fetchedAt);
    }
    int keptCount=0;
    U64 keptBytes=0;
    TuKept(o,keptCount,keptBytes);
    j.Open('{').Set("ready",!o.tuFolder.empty()).Set("folder",o.tuFolder).Set("lookedAt",lookedAt).Set("nextAt",o.tuAuto && !o.tuFolder.empty() ? TuLastSlot(o.tuAutoHour)+86400 : 0LL)
     .Set("pending",pending).Key("kept").Open('{').Set("count",keptCount).Set("bytes",(unsigned long long)keptBytes).Close('}');
    j.Key("none").Open('[');
    for(size_t i=0;i<games.size();++i) {
        std::map<DWORD,TuTitle>::const_iterator t=info.find(games[i].titleId);
        if(t!=info.end() && t->second.fetchedAt && tu::ForMedia(t->second.offers,games[i].mediaId).empty()) j.String(config::ToUtf8(WithoutIso(games[i].name)));
    }
    j.Close(']');
    j.Set("version",version).Set("auto",o.tuAuto).Key("scan").Open('{').Set("running",scan.running).Set("done",scan.done).Set("total",scan.total).Set("found",scan.found).Set("ended",scan.endedAt).Close('}');
    j.Key("consoles").Open('[');
    for(size_t k=0;k<consoles.size();++k) {
        std::map<DWORD,ConsoleTus>::const_iterator t=checks.find(consoles[k]->address);
        j.Open('{').Set("address",std::string(consoles[k]->text)).Set("checked",t==checks.end() ? 0LL : t->second.checkedAt).Set("error",t==checks.end() ? std::string() : t->second.error).Close('}');
    }
    j.Close(']').Key("games").Open('[');
    for(size_t i=0;i<games.size();++i) {
        const IsoFile& g=games[i];
        std::map<DWORD,TuTitle>::const_iterator t=info.find(g.titleId);
        if(t==info.end()) continue;
        std::vector<tu::Offer> offers=tu::ForMedia(t->second.offers,g.mediaId);
        if(offers.empty()) continue;
        j.Open('{').Set("game",config::ToUtf8(WithoutIso(g.name))).Set("titleId",Hex8(g.titleId)).Set("mediaId",Hex8(g.mediaId)).Key("newest");
        TuOfferJson(j,offers[0],g.titleId,o);
        j.Key("consoles").Open('[');
        for(size_t k=0;k<consoles.size();++k) {
            const Console& c=*consoles[k];
            std::map<DWORD,ConsoleTus>::const_iterator ct=checks.find(c.address);
            TuStanding st=ct!=checks.end() ? TuStandingOf(ct->second,g.titleId,g.mediaId,offers,o) : TuStanding();
            bool hasGame=ConsoleHasGame(c,g);
            j.Open('{').Set("address",std::string(c.text)).Set("hasGame",hasGame).Set("checked",ct!=checks.end() && ct->second.checkedAt!=0)
             .Set("newest",st.has==0).Set("has",st.has>=0 ? offers[size_t(st.has)].name : std::string()).Set("hasVersion",st.has>=0 ? offers[size_t(st.has)].version : 0).Set("other",st.other)
             .Set("newestOff",st.newestOff).Set("behind",hasGame && st.behind).Close('}');
        }
        j.Close(']').Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// Starting a game from the dashboard -------------------------------------------

// The library's game listed as name (without .iso, in UTF-8); false if it isn't there.
bool LibraryGame(const std::string& name, IsoFile& game) {
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i) if(config::ToUtf8(WithoutIso(GamesList[i].name))==name) { game=GamesList[i]; return true; }
    return false;
}

// Starts game on console c through Aurora's web server: from its tile, or
// from its copy installed on the hard drive (an extracted one; a Games on
// Demand copy can't be started this way yet). With preferInstalled the
// installed copy goes first, so the tile's "which copy?" question can't
// hold the start up; one Aurora can't start from here (on a USB drive)
// leaves it to the tile. how says which it was: installed or tile. The
// console leaves what it runs, a game too (the page asks first).
const double StartWaitMost = 20, PowerWaitMost = 5;
bool StartOn(Console& c, const IsoFile& game, bool preferInstalled, std::string& how, std::string& error) {
    Options o=Current();
    // An installed copy's file: default.xex, or an original Xbox game's default.xbe.
    std::string tile, installed, elsewhere, installedExec="default.xex", elsewhereExec="default.xex";
    bool god=false;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        std::map<std::string,std::string>::const_iterator t=c.tiles.find(Lower(game.name));
        if(t!=c.tiles.end()) tile=o.xboxFolder+"/"+t->second;
        t=c.godTiles.find(Lower(game.name));
        if(tile.empty() && t!=c.godTiles.end()) tile=t->second;  // A Games on Demand tile's folder, as it is.
        for(size_t i=0;i<c.installed.size() && installed.empty() && game.titleId;++i) {
            const InstalledGame& g=c.installed[i];
            if(g.titleId!=game.titleId || g.disc!=game.disc) continue;
            size_t cut=g.path.rfind('/');
            std::string at=g.path.substr(0,cut), file=g.path.substr(cut+1);
            if(g.god) god=true;
            else if(!DevicePath(at).empty()) { installed=at; installedExec=file; }
            else if(elsewhere.empty()) { elsewhere=at; elsewhereExec=file; }
        }
    }
    std::string folder=(preferInstalled || tile.empty()) && !installed.empty() ? installed : !tile.empty() ? tile : elsewhere;
    std::string exec=folder==installed ? installedExec : folder==elsewhere && folder!=tile ? elsewhereExec : "default.xex";
    how=folder.empty() ? std::string() : folder==tile ? "tile" : "installed";
    if(folder.empty()) {
        error=god ? "It's installed on that console as Games on Demand; start it in Aurora."
                  : "That console has no tile for it yet: its game folders are written while it's in Aurora.";
        return false;
    }
    std::string device=DevicePath(folder);
    if(device.empty()) { error="Aurora starts games from the dashboard on the hard drive only, and this one is in "+folder+"."; return false; }
    // Aurora ends as the game starts: not while this server writes to it.
    std::string why;
    if(!SafeSoon(c,StartWaitMost,why)) { error="Not now: "+why+". Try again in a moment."; return false; }
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,8);
    if(!aurora.Launch(device,exec)) {
        error=aurora.Error()+".";
        XboxLog(c,"couldn't start %s from the dashboard: %s",WithoutIso(game.name).c_str(),error.c_str());
        return false;
    }
    XboxLog(c,"started %s from the dashboard (%s).",WithoutIso(game.name).c_str(),folder.c_str());
    XboxEvent(c,EventPlay,WithoutIso(game.name)+" started from the dashboard");
    // Its return to Aurora, to look at it again and back up its saves (see FollowLaunch).
    c.launchLeft=false;
    { std::lock_guard<std::mutex> hold(ConsoleLock); c.launchedGame=game.name; }
    c.probeAt=(long long)((Now()+FirstProbeSeconds)*1000);
    long long launched=(long long)(Now()*1000);
    c.launchedAt=launched;
    // Who plays it, for Last played (a tile's game is followed as NetISO mounts it).
    if(how=="installed") FollowPlayers(c,config::ToUtf8(WithoutIso(game.name)),game.titleId,0,launched);
    return true;
}

// Which copy of game Start on all starts on consoles: "installed" when each
// has it installed (as Aurora starts it from here), "tile" when some have it
// installed and the others not but every one has its tile (the copy on this
// PC for all), "" otherwise (each its own way, as StartOn picks).
std::string SameCopy(const std::vector<Console*>& consoles, const IsoFile& game) {
    int installed=0, tiles=0, known=0;
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t i=0;i<consoles.size();++i) {
        if(!consoles[i]) continue;
        const Console& c=*consoles[i];
        ++known;
        if(c.tiles.count(Lower(game.name)) || c.godTiles.count(Lower(game.name))) ++tiles;
        bool has=false;
        for(size_t k=0;k<c.installed.size() && !has && game.titleId;++k) {
            const InstalledGame& g=c.installed[k];
            has=g.titleId==game.titleId && g.disc==game.disc && !g.god && !DevicePath(g.path.substr(0,g.path.rfind('/'))).empty();
        }
        installed+=has;
    }
    if(!known) return std::string();
    if(installed==known) return "installed";
    if(installed && tiles==known) return "tile";
    return std::string();
}

// POST /api/play {game, console}: starts a game on a console, its installed
// copy if it has one, else its tile.
bool Play(const web::Value& v, std::string& error) {
    std::string name, address, how;
    if(!Text(v,"game",name) || !Text(v,"console",address)) { error="Send the game and the console."; return false; }
    DWORD at=inet_addr(address.c_str());
    Console* c=at==INADDR_NONE || !at ? NULL : ConsoleIfKnown(at);
    if(!c) { error="That console hasn't used NetDisc360 since it started."; return false; }
    IsoFile game;
    if(!LibraryGame(name,game)) { error="That game isn't in your folders any more."; return false; }
    return StartOn(*c,game,true,how,error);
}

// "Check my setup" -------------------------------------------------------------

// Text to share without the addresses and Windows user names in it.
// The console a dashboard request names (by its address), if it has used
// this server; else NULL with why in error.
Console* AskedConsole(const std::string& address, std::string& error) {
    DWORD at=inet_addr(address.c_str());
    Console* c=address.empty() || at==INADDR_NONE ? NULL : ConsoleIfKnown(at);
    if(!c) error="That console hasn't used NetDisc360 since it started.";
    return c;
}

// What the console's Aurora says about it (its web server): temperatures,
// the profiles signed in and what runs. Each as Aurora gives it, or null.
// Asked only while the dashboard shows it, so nothing polls the console.
void ConsoleStatus(const std::string& address, web::Reply& out) {
    std::string error;
    Console* c=AskedConsole(address,error);
    if(!c) { out.Error(400,error); return; }
    Options o=Current();
    AuroraWeb aurora(c->address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
    const char* parts[][3]={ { "temperature", "/temperature", "/getTemperatureInfo" }, { "profiles", "/profile", "/getProfileInfo" },
                             { "title", "/title", "/getGameInfo" }, { "memory", "/memory", "/getMemoryInfo" } };
    web::Json j;
    j.Open('{');
    bool any=false;
    for(size_t i=0;i<sizeof(parts)/sizeof(parts[0]);++i) {
        std::string body;
        web::Value v;
        j.Key(parts[i][0]);
        if(aurora.Get(parts[i][1],parts[i][2],body) && web::Parse(body,v)) { j.Raw(body); any=true; }
        else {
            j.Null();
            if(!any && aurora.Error().find("doesn't answer")!=std::string::npos) break;  // Off, or in a game without it.
        }
    }
    if(!any) { out.Error(400,aurora.Error()+"."); return; }
    j.Close('}');
    out.body=j.Text();
}

// The console's screenshots (Aurora's list, as it gives it), one as an image,
// taking one and deleting one.
void Screenshots(const web::Request& r, const web::Value& body, web::Reply& out) {
    std::string address=r.Param("address"), id=r.Param("id"), error;
    Text(body,"address",address);
    Text(body,"id",id);
    Console* c=AskedConsole(address,error);
    if(!c) { out.Error(400,error); return; }
    Options o=Current();
    AuroraWeb aurora(c->address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,r.path=="/api/console/screenshot" ? 30 : 8);
    bool ok;
    if(r.path=="/api/console/screenshots") {
        web::Value v;
        ok=aurora.Screenshots(out.body) && web::Parse(out.body,v);
        if(ok && v.type!=web::Value::Array) out.body="["+out.body+"]";
    } else if(r.path=="/api/console/screenshot" && r.method=="GET") ok=aurora.Screenshot(id,out.body,out.type);
    else if(r.path=="/api/console/screenshot/take") {
        ok=aurora.TakeScreenshot();
        if(ok) { XboxLog(*c,"took a screenshot (asked on the dashboard)."); out.body="{\"ok\":true}"; }
    } else {
        ok=aurora.DeleteScreenshot(id);
        if(ok) { XboxLog(*c,"deleted the screenshot %s (asked on the dashboard).",id.c_str()); out.body="{\"ok\":true}"; }
    }
    if(!ok) out.Error(400,aurora.Error().empty() ? std::string("Aurora's answer wasn't a list.") : aurora.Error()+".");
}

// Turns a console off or restarts it (its debug monitor), or starts Aurora
// again on it (Aurora's web server), from a game too: action off, restart or
// aurora. A restart is a cold one, as with the power button: DashLaunch loads
// its plugins again.
bool PowerOn(Console& console, const std::string& action, std::string& error) {
    Console* c=&console;
    Options o=Current();
    std::string why;
    if((action=="off" || action=="restart" || action=="aurora") && !SafeSoon(*c,PowerWaitMost,why)) { error="Not now: "+why+". Try again in a moment."; return false; }
    if(action=="off") {
        if(!Xbdm(c->address,o.xbdmPort,"shutdown",error)) { error="It can't be turned off from here: "+error+"."; return false; }
        XboxLog(*c,"turned off (asked on the dashboard).");
        XboxEvent(*c,EventXbox,"Turned off from the dashboard");
        return true;
    }
    if(action=="restart") {
        if(!Xbdm(c->address,o.xbdmPort,"magicboot COLD",error)) { error="It can't be restarted from here: "+error+"."; return false; }
        XboxLog(*c,"restarting (asked on the dashboard).");
        XboxEvent(*c,EventXbox,"Restarted from the dashboard");
        c->launchedAt=0;
        return true;
    }
    if(action!="aurora") { error="Send action off, restart or aurora."; return false; }
    std::string folder=DevicePath(o.aurora);
    if(folder.empty()) { error="Aurora is restarted from the dashboard only when it's on the hard drive, and it's in "+o.aurora+"."; return false; }
    AuroraWeb aurora(c->address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,8);
    std::string running, exec="Aurora.xex";
    // Aurora's own name for its XEX, when it's what runs.
    if(aurora.Title(running)) {
        size_t cut=running.rfind('\\');
        if(cut!=std::string::npos && !_stricmp(running.substr(0,cut).c_str(),folder.c_str())) exec=running.substr(cut+1);
    }
    if(!aurora.Launch(folder,exec)) { error=aurora.Error()+"."; return false; }
    XboxLog(*c,"Aurora started again (asked on the dashboard).");
    XboxEvent(*c,EventXbox,"Aurora restarted from the dashboard");
    c->launchedAt=0;
    c->recheck=true;  // Back in Aurora: what's installed and its title updates are looked at again.
    return true;
}

// "Set up this console" ---------------------------------------------------------

// The plugin set (pluginSet: file names in slot order) rolled out to a console
// from a folder on this computer holding the plugin files (pluginKit), as the
// Consoles page asks: launch.ini's plugin lines become the set, a file the
// console lacks is copied next to its other plugins, and each plugin's own
// settings files (<name>.ini, <name>.xex.txt) end up both at the top of that
// drive and next to the plugin, as the plugins and the launcher read them from
// either; none is overwritten or deleted. launch.ini is backed up first, on the
// console (launch.ini.netdisc-<time>.bak beside it) and here, and a backup can
// be put back. DashLaunch loads plugins as the console starts: it takes a
// restart. NetISO.xex, xbdm.xex and JRPC2.xex can't be shared, so NetDisc360
// has none of its own: they come from the kit folder.
const int PluginSlots = 5;  // DashLaunch reads plugin1 to plugin5.
const size_t PluginMost = 16 << 20, PluginConfigMost = 64 << 10;

std::string FileOf(const std::string& path) { size_t cut=path.find_last_of("/\\"); return cut==std::string::npos ? path : path.substr(cut+1); }
std::string FolderOfFtp(const std::string& path) { size_t cut=path.rfind('/'); return cut==std::string::npos ? std::string() : path.substr(0,cut); }
std::string KitPath(const std::string& folder, const std::string& name) {
    if(folder.empty()) return name;
    char last=folder[folder.size()-1];
    return last=='/' || last=='\\' ? folder+name : InFolder(folder,name);
}

// DashLaunch's spelling of a path Aurora's FTP server has (/Usb0/Plugins/x.xex: Usb:\Plugins\x.xex).
std::string DashPath(const std::string& ftpPath) {
    size_t slash=ftpPath.find('/',1);
    std::string device=ftpPath.substr(1,slash==std::string::npos ? std::string::npos : slash-1);
    std::string rest=slash==std::string::npos ? std::string() : ftpPath.substr(slash), lower=Lower(device);
    if(lower=="usb0") device="Usb"; else if(lower=="hdd1") device="Hdd";
    std::replace(rest.begin(),rest.end(),'/','\\');
    return device+":"+rest;
}

// The plugin set's file names, each once, at most PluginSlots.
std::vector<std::string> PluginSetNames(const std::string& text) {
    std::vector<std::string> out;
    for(size_t at=0;at<=text.size();) {
        size_t end=text.find_first_of(",;",at);
        if(end==std::string::npos) end=text.size();
        std::string name=FileOf(Trim(text.substr(at,end-at)));
        at=end+1;
        bool listed=false;
        for(size_t i=0;i<out.size() && !listed;++i) listed=!_stricmp(out[i].c_str(),name.c_str());
        if(!name.empty() && !listed) out.push_back(name);
    }
    return out;
}

// launch.ini's text with its [Plugins] section's pluginN lines replaced by
// paths, in slot order, where the first of them was; every other line, a
// plugin line commented out too, stays as it was. No [Plugins]: one is added.
std::string WithPlugins(const std::string& text, const std::vector<std::string>& paths) {
    const char* eol=text.find("\r\n")!=std::string::npos || text.find('\n')==std::string::npos ? "\r\n" : "\n";
    std::string lines;
    for(size_t i=0;i<paths.size();++i) lines+="plugin"+Number((long long)i+1)+" = "+paths[i]+eol;
    std::string out;
    bool placed=false, inPlugins=false, sawPlugins=false;
    auto ended=[&out,eol]() { if(!out.empty() && out[out.size()-1]!='\n') out+=eol; };
    for(size_t at=0;at<text.size();) {
        size_t end=text.find('\n',at);
        size_t next=end==std::string::npos ? text.size() : end+1;
        std::string raw=text.substr(at,next-at), line=Trim(raw);
        at=next;
        if(!line.empty() && line[0]=='[') {
            if(inPlugins && !placed) { ended(); out+=lines; placed=true; }
            inPlugins=!Lower(line).compare(0,9,"[plugins]");
            sawPlugins=sawPlugins || inPlugins;
            ended();
            out+=raw;
            continue;
        }
        size_t equals=line.find('=');
        std::string key=equals==std::string::npos ? std::string() : Lower(Trim(line.substr(0,equals)));
        if(inPlugins && key.size()==7 && !key.compare(0,6,"plugin") && key[6]>='1' && key[6]<='9') {
            if(!placed) { ended(); out+=lines; placed=true; }
            continue;
        }
        out+=raw;
    }
    if(inPlugins && !placed) { ended(); out+=lines; placed=true; }
    if(!sawPlugins) { ended(); if(!out.empty()) out+=eol; out+=std::string("[Plugins]")+eol+lines; }
    return out;
}

// A file in the kit folder: its bytes, if it's there.
bool KitFile(const Options& o, const std::string& name, std::string& data, size_t most) {
    if(o.pluginKit.empty()) return false;
    std::vector<config::Entry> files=config::Files(o.pluginKit);
    for(size_t i=0;i<files.size();++i)
        if(!_stricmp(files[i].name.c_str(),name.c_str())) return config::ReadFile(KitPath(o.pluginKit,files[i].name),data,most);
    return false;
}
// A plugin's own settings files' names: <name>.ini and <name>.xex.txt (the
// way NetISO.xex names its own).
std::vector<std::string> PluginConfigs(const std::string& file) {
    std::string base=file.size()>4 && !_stricmp(file.c_str()+file.size()-4,".xex") ? file.substr(0,file.size()-4) : file;
    std::vector<std::string> out;
    out.push_back(base+".ini");
    out.push_back(file+".txt");
    return out;
}

bool FtpHas(FtpClient& ftp, const std::string& folder, const std::string& name, U64* size = NULL) {
    std::vector<FtpEntry> entries;
    if(!ftp.List(folder.c_str(),entries)) return false;
    for(size_t i=0;i<entries.size();++i)
        if(!entries[i].folder && !_stricmp(entries[i].name.c_str(),name.c_str())) { if(size) *size=entries[i].size; return true; }
    return false;
}

// What setting the console up does: launch.ini's new text, the plugins (each
// its slot's path and where it comes from) and the files copied.
struct SetupPlan {
    LaunchIni ini;
    std::string folder;                       // Where new plugins go (FTP path).
    std::vector<std::string> paths, from;     // Per slot: DashLaunch path; "console" or "kit".
    std::vector<std::pair<std::string,std::string> > copies;  // FTP path, its bytes (from the kit, or the other copy, or made).
    std::vector<std::string> copied;          // What each copy is, for the page.
    std::string text;
};

// The plan for plugins (file names, or launch.ini paths to keep, in slot
// order) on the console logged in on ftp. False with why in error.
bool PlanSetup(FtpClient& ftp, const Options& o, const std::vector<std::string>& plugins, SetupPlan& plan, std::string& error) {
    if(!ReadLaunchIni(ftp,plan.ini,true)) { error=std::string("Couldn't read launch.ini: ")+ftp.Error(); return false; }
    if(plan.ini.path.empty()) { error="There's no launch.ini on its USB drive or hard drive: DashLaunch's installer writes one."; return false; }
    if(plugins.size()>size_t(PluginSlots)) { error="DashLaunch loads 5 plugins at most."; return false; }
    // New plugins go where its plugins are (the first one's folder), else in
    // Plugins on launch.ini's drive.
    for(size_t i=0;i<plan.ini.plugins.size() && plan.folder.empty();++i) {
        std::string path=FtpPath(plan.ini.plugins[i].second);
        if(!path.empty()) plan.folder=FolderOfFtp(path);
    }
    std::string drive=plan.ini.path.substr(0,plan.ini.path.find('/',1));
    if(plan.folder.empty()) plan.folder=drive+"/Plugins";
    std::string top=plan.folder.substr(0,plan.folder.find('/',1));
    for(size_t i=0;i<plugins.size();++i) {
        std::string name=FileOf(plugins[i]), path;
        if(name.empty() || name.find_first_of(":*?\"<>|")!=std::string::npos) { error="\""+plugins[i]+"\" isn't a plugin's file name."; return false; }
        for(size_t k=0;k<plan.ini.plugins.size() && path.empty();++k)
            if(!_stricmp(FileOf(plan.ini.plugins[k].second).c_str(),name.c_str())) path=plan.ini.plugins[k].second;
        std::string ftpPath=path.empty() ? plan.folder+"/"+name : FtpPath(path);
        for(size_t k=0;k<plan.paths.size();++k)
            if(!_stricmp(FileOf(plan.paths[k]).c_str(),name.c_str())) { error=name+" is in the list twice."; return false; }
        if(!path.empty() && FtpHas(ftp,FolderOfFtp(ftpPath),name)) { plan.paths.push_back(path); plan.from.push_back("console"); }
        else {
            std::string data;
            if(!KitFile(o,name,data,PluginMost))
                { error=name+" isn't on the console"+(o.pluginKit.empty() ? std::string(", and no folder with plugin files is chosen.") : ", nor in "+o.pluginKit+"."); return false; }
            plan.copies.push_back(std::make_pair(ftpPath,data));
            plan.copied.push_back(DashPath(ftpPath)+", from "+o.pluginKit);
            plan.paths.push_back(DashPath(ftpPath));
            plan.from.push_back("kit");
        }
        // Its settings files at the drive's top and beside it: the one there is
        // copied to where it's missing; with neither, the kit's.
        std::string beside=FolderOfFtp(ftpPath);
        bool one=!_stricmp(beside.c_str(),top.c_str());  // A plugin at the drive's top: one place.
        std::vector<std::string> configs=PluginConfigs(name);
        for(size_t c=0;c<configs.size();++c) {
            std::string places[2]={top+"/"+configs[c],beside+"/"+configs[c]};
            bool has[2];
            has[0]=FtpHas(ftp,top,configs[c]);
            has[1]=one ? has[0] : FtpHas(ftp,beside,configs[c]);
            if(has[0] && has[1]) continue;
            std::vector<unsigned char> bytes;
            std::string data, made;
            if(has[0] || has[1]) {
                const std::string& at=places[has[0] ? 0 : 1];
                if(!ftp.Retrieve(at.c_str(),bytes,PluginConfigMost)) continue;
                data.assign(bytes.begin(),bytes.end());
                made="a copy of "+DashPath(at);
            } else if(KitFile(o,configs[c],data,PluginConfigMost)) made="from "+o.pluginKit;
            else if(Lower(configs[c])=="netiso.xex.txt") {
                // NetISO.xex reads the server's address from it: this computer's.
                DWORD here=ftp.LocalAddress();
                if(!here) continue;
                char text[16]; AddressText(here,text,sizeof(text));
                data=std::string(text)+"\r\n";
                made="naming this computer ("+std::string(text)+")";
            } else continue;
            for(int k=0;k<(one ? 1 : 2);++k) if(!has[k]) {
                plan.copies.push_back(std::make_pair(places[k],data));
                plan.copied.push_back(DashPath(places[k])+", "+made);
            }
        }
    }
    plan.text=WithPlugins(plan.ini.text,plan.paths);
    return true;
}

// The console a setup request names, logged in, when it's in Aurora and
// this server isn't working on it already.
Console* SetupConsole(const std::string& address, std::string& error) {
    Console* c=AskedConsole(address,error);
    if(!c) return NULL;
    if(PlaysNow(*c)) { error="It's playing a game: set it up in Aurora."; return NULL; }
    return c;
}

std::string StampNow() {
    time_t t=time(NULL);
    struct tm local;
    char text[32]="0";
#ifdef _WIN32
    bool known=!localtime_s(&local,&t);
#else
    bool known=localtime_r(&t,&local)!=NULL;
#endif
    if(known) strftime(text,sizeof(text),"%Y%m%d-%H%M%S",&local);
    return text;
}

// launch.ini as it is now, kept on the console beside it and here
// (Backups/Consoles/<address>), before a change. The console's copy's name in name.
bool BackUpLaunchIni(FtpClient& ftp, const Console& c, const Options& o, const LaunchIni& ini, std::string& name, std::string& error) {
    name="launch.ini.netdisc-"+StampNow()+".bak";
    if(!StoreChecked(ftp,FolderOfFtp(ini.path)+"/"+name,ini.text)) { error=std::string("Couldn't back up launch.ini on the console: ")+ftp.Error(); return false; }
    std::string here=BackupFolder(o);
    if(!here.empty()) {
        std::string folder=KitPath(KitPath(here,"Consoles"),c.text);
        config::MakeFolder(here); config::MakeFolder(KitPath(here,"Consoles")); config::MakeFolder(folder);
        if(!config::WriteFile(KitPath(folder,name),ini.text,false)) XboxLog(c,"couldn't keep a copy of its launch.ini in %s.",config::FromUtf8(folder).c_str());
    }
    XboxLog(c,"its launch.ini (%s) backed up as %s.",ini.path.c_str(),name.c_str());
    return true;
}

void SetupJson(web::Json& j, FtpClient& ftp, const Options& o, const SetupPlan* plan, const LaunchIni& ini) {
    j.Set("launchIni",ini.path).Set("launchIniText",ini.text).Set("kit",o.pluginKit).Key("set").Open('[');
    std::vector<std::string> set=PluginSetNames(o.pluginSet);
    for(size_t i=0;i<set.size();++i) j.String(set[i]);
    j.Close(']').Key("plugins").Open('[');
    for(size_t i=0;i<ini.plugins.size();++i) {
        std::string path=FtpPath(ini.plugins[i].second);
        j.Open('{').Set("slot",ini.plugins[i].first).Set("path",ini.plugins[i].second).Set("name",FileOf(ini.plugins[i].second))
         .Set("found",!path.empty() && FtpHas(ftp,FolderOfFtp(path),FileOf(path))).Close('}');
    }
    j.Close(']').Key("kitFiles").Open('[');
    if(!o.pluginKit.empty()) {
        std::vector<config::Entry> files=config::Files(o.pluginKit);
        for(size_t i=0;i<files.size();++i)
            if(files[i].name.size()>4 && !_stricmp(files[i].name.c_str()+files[i].name.size()-4,".xex")) j.String(files[i].name);
    }
    j.Close(']');
    // The console's backups of launch.ini, newest first.
    j.Key("backups").Open('[');
    std::vector<FtpEntry> entries;
    std::vector<std::string> backups;
    if(!ini.path.empty() && ftp.List(FolderOfFtp(ini.path).c_str(),entries))
        for(size_t i=0;i<entries.size();++i)
            if(!entries[i].folder && !Lower(entries[i].name).compare(0,19,"launch.ini.netdisc-")) backups.push_back(entries[i].name);
    std::sort(backups.rbegin(),backups.rend());
    for(size_t i=0;i<backups.size();++i) j.String(backups[i]);
    j.Close(']');
    if(plan) {
        j.Set("text",plan->text).Set("folder",DashPath(plan->folder)).Key("slots").Open('[');
        for(size_t i=0;i<plan->paths.size();++i) j.Open('{').Set("path",plan->paths[i]).Set("from",plan->from[i]).Close('}');
        j.Close(']').Key("copies").Open('[');
        for(size_t i=0;i<plan->copied.size();++i) j.String(plan->copied[i]);
        j.Close(']');
    }
}

// GET /api/console/setup?address=: its launch.ini, plugins and backups, the
// plugin set and the kit folder's plugins.
// POST /api/console/setup {address, plugins: [file names in slot order], apply}:
// what it would do (text, slots, copies), or with apply, does it.
void ConsoleSetup(const std::string& address, const web::Value* v, web::Reply& out) {
    std::string error;
    Console* c=SetupConsole(address,error);
    if(!c) { out.Error(400,error); return; }
    Options o=Current();
    bool apply=false, post=v!=NULL;
    std::vector<std::string> plugins;
    if(post) {
        Bool(*v,"apply",apply);
        const web::Value* list=v->Get("plugins");
        if(!list || list->type!=web::Value::Array) { out.Error(400,"Send the plugins, in slot order."); return; }
        for(size_t i=0;i<list->items.size();++i) if(list->items[i].type==web::Value::String) plugins.push_back(list->items[i].text);
    }
    std::string why;
    if(apply && !SafeSoon(*c,PowerWaitMost,why)) { out.Error(409,"Not now: "+why+". Try again in a moment."); return; }
    Busy busy(c);
    FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { out.Error(502,std::string("Aurora's FTP server doesn't answer (it does while Aurora is on screen): ")+ftp.Error()); return; }
    SetupPlan plan;
    web::Json j;
    j.Open('{');
    if(!post) {
        LaunchIni ini;
        if(!ReadLaunchIni(ftp,ini,true)) { out.Error(502,std::string("Couldn't read launch.ini: ")+ftp.Error()); return; }
        SetupJson(j,ftp,o,NULL,ini);
        ftp.Close();
        out.body=j.Close('}').Text();
        return;
    }
    if(!PlanSetup(ftp,o,plugins,plan,error)) { ftp.Close(); out.Error(400,error); return; }
    std::string base;
    if(apply && Text(*v,"base",base) && base!=web::Sha256Hex(plan.ini.text)) { ftp.Close(); out.Error(409,"launch.ini changed since it was read: look at it again."); return; }
    if(apply) {
        std::string backup;
        if(!BackUpLaunchIni(ftp,*c,o,plan.ini,backup,error)) { ftp.Close(); out.Error(502,error); return; }
        for(size_t i=0;i<plan.copies.size();++i) {
            EnsureFolder(ftp,FolderOfFtp(plan.copies[i].first));
            if(!StoreChecked(ftp,plan.copies[i].first,plan.copies[i].second)) {
                std::string failed=std::string("Couldn't write ")+DashPath(plan.copies[i].first)+": "+ftp.Error()+". launch.ini wasn't changed.";
                ftp.Close(); out.Error(502,failed); return;
            }
        }
        if(!StoreChecked(ftp,plan.ini.path,plan.text)) {
            std::string failed=std::string("Couldn't write launch.ini: ")+ftp.Error()+". Its backup is "+backup+".";
            ftp.Close(); out.Error(502,failed); return;
        }
        std::string list;
        for(size_t i=0;i<plan.paths.size();++i) list+=(i ? ", " : "")+FileOf(plan.paths[i]);
        XboxLog(*c,"set up: its launch.ini loads %s (%s copied). Restart it to load them.",list.empty() ? "no plugins" : list.c_str(),Count(int(plan.copies.size()),"file","files").c_str());
        XboxEvent(*c,EventWarning,"Set up: restart it to load its plugins");
        j.Set("applied",true).Set("backup",backup);
    }
    SetupJson(j,ftp,o,&plan,plan.ini);
    j.Set("base",web::Sha256Hex(plan.ini.text));
    ftp.Close();
    out.body=j.Close('}').Text();
}

// POST /api/console/setup/restore {address, backup}: launch.ini as that
// backup (on the console) has it, after backing up the one there now.
bool RestoreLaunchIni(const web::Value& v, std::string& done, std::string& error) {
    std::string address, name, why;
    Text(v,"address",address);
    Console* c=SetupConsole(address,error);
    if(!c) return false;
    if(!Text(v,"backup",name) || Lower(name).compare(0,19,"launch.ini.netdisc-") || name.find_first_of("/\\")!=std::string::npos) { error="Send one of its launch.ini backups."; return false; }
    if(!SafeSoon(*c,PowerWaitMost,why)) { error="Not now: "+why+". Try again in a moment."; return false; }
    Options o=Current();
    Busy busy(c);
    FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { error=std::string("Aurora's FTP server doesn't answer: ")+ftp.Error(); return false; }
    LaunchIni ini;
    std::vector<unsigned char> data;
    if(!ReadLaunchIni(ftp,ini,true) || ini.path.empty()) { error="Couldn't read its launch.ini."; ftp.Close(); return false; }
    if(!ftp.Retrieve((FolderOfFtp(ini.path)+"/"+name).c_str(),data,256<<10)) { error="That backup isn't there."; ftp.Close(); return false; }
    std::string backup;
    if(!BackUpLaunchIni(ftp,*c,o,ini,backup,error)) { ftp.Close(); return false; }
    if(!StoreChecked(ftp,ini.path,std::string(data.begin(),data.end()))) { error=std::string("Couldn't write launch.ini: ")+ftp.Error(); ftp.Close(); return false; }
    ftp.Close();
    XboxLog(*c,"its launch.ini put back as %s had it (the one before is %s). Restart it to load its plugins.",name.c_str(),backup.c_str());
    XboxEvent(*c,EventWarning,"launch.ini put back: restart it");
    done=backup;
    return true;
}

// POST /api/console/identify {address}: "This is <name> (<address>)" on its screen.
bool Identify(const web::Value& v, std::string& error) {
    std::string address;
    Text(v,"address",address);
    Console* c=AskedConsole(address,error);
    if(!c) return false;
    if(!ShowName(*c,Current(),error)) { error="It can't show a message: "+error+"."; return false; }
    return true;
}

// POST /api/console/power {address, action}.
bool Power(const web::Value& v, std::string& error) {
    std::string address, action;
    Text(v,"address",address);
    Text(v,"action",action);
    Console* c=AskedConsole(address,error);
    return c && PowerOn(*c,action,error);
}

// The LAN party ------------------------------------------------------------------
//
// The dashboard's LAN party page (see party.h): the party itself, its team
// raffle and seats, its theme's pictures, and the commands for all its
// consoles at once (Start on all, Back to Aurora on all, Turn off all).

// Whether address is a console the dashboard knows, written as it writes
// addresses (see CanonicalAddress): one that used this server since it
// started, or one the settings file remembers.
bool KnownAddress(const std::string& address) {
    if(CanonicalAddress(address).empty()) return false;
    if(ConsoleIfKnown(inet_addr(address.c_str()))) return true;
    std::lock_guard<std::mutex> hold(SettingsLock);
    for(size_t i=0;i<Known.size();++i) if(Known[i].address==address) return true;
    return false;
}

// A list of strings from the page; false if it isn't one.
bool Strings(const web::Value& v, std::vector<std::string>& out) {
    out.clear();
    if(v.type!=web::Value::Array) return false;
    for(size_t i=0;i<v.items.size();++i) {
        if(v.items[i].type!=web::Value::String) return false;
        out.push_back(v.items[i].text);
    }
    return true;
}

// Consoles the page names for the party: known ones, each once, as
// addresses; false with why in error otherwise.
bool PartyConsoles(const web::Value& v, const char* what, std::vector<std::string>& out, std::string& error) {
    std::vector<std::string> list;
    if(!Strings(v,list)) { error=std::string(what)+" is a list of console addresses."; return false; }
    out.clear();
    for(size_t i=0;i<list.size();++i) {
        if(!KnownAddress(list[i])) { error=list[i]+" isn't a console NetDisc360 knows."; return false; }
        if(std::find(out.begin(),out.end(),list[i])==out.end()) out.push_back(list[i]);
    }
    return true;
}

// POST /api/party: changes any of active, name, theme {preset, accent,
// accent2, person, age}, gamemaster, consoles, guests [{name, here}], teams,
// together and apart [[name, name]]. Typing the guest list again replaces
// it (it's kept from one party to the next); the Gamemaster's console is
// always one of the party's, its first. A party that ends leaves the next
// one its guests, consoles, theme and rules, but no one here and no
// rounds, teams or seats.
bool ChangeParty(const web::Value& v, std::string& error) {
    if(v.type!=web::Value::Object) { error="Send the party as a JSON object."; return false; }
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    Party was=CurrentParty(), next=was;
    const web::Value* f;
    std::string text;
    if((f=v.Get("active"))) {
        if(f->type!=web::Value::Bool) { error="active is true or false."; return false; }
        next.active=f->boolean;
        // A new party counts its own rounds won.
        if(!was.active && next.active) {
            next.wins.clear(); next.game.clear(); next.started=(long long)time(NULL);
            std::lock_guard<std::mutex> hold(FeedLock);
            Feed.clear();
        }
        if(was.active && !next.active) {
            for(size_t i=0;i<next.guests.size();++i) next.guests[i].here=false;
            next.round=0; next.drawn=false; next.kept=false;
            next.drawnTeams.clear(); next.seats.clear(); next.note.clear(); next.last.clear();
        }
    }
    if((f=v.Get("name"))) {
        if(f->type!=web::Value::String) { error="The party's name is text."; return false; }
        if(!CleanName(f->text,0,PartyNameMost,"The party's name",next.name,error)) return false;
    }
    if((f=v.Get("theme"))) {
        if(f->type!=web::Value::Object) { error="theme is an object."; return false; }
        if(Text(*f,"preset",text)) {
            if(!KnownPreset(text)) { error="The theme is classic, birthday, company or retro."; return false; }
            next.theme.preset=text;
        }
        if((Text(*f,"accent",text) && !CleanColour(text,next.theme.accent)) || (Text(*f,"accent2",text) && !CleanColour(text,next.theme.accent2))) {
            error="The theme's colours are written like #107c10."; return false;
        }
        if(Text(*f,"person",text) && !CleanName(text,0,GuestNameMost,"The birthday person's name",next.theme.person,error)) return false;
        if(!Whole(*f,"age",0,150,next.theme.age,error) && !error.empty()) return false;
    }
    if((f=v.Get("guests"))) {
        if(f->type!=web::Value::Array) { error="guests is a list of {name, here}."; return false; }
        if(f->items.size()>PartyGuestsMost) { error="A party has "+Number(PartyGuestsMost)+" guests at most."; return false; }
        next.guests.clear();
        for(size_t i=0;i<f->items.size();++i) {
            const web::Value& g=f->items[i];
            PartyGuest guest={std::string(),false};
            if(g.type!=web::Value::Object || !Text(g,"name",text)) { error="guests is a list of {name, here}."; return false; }
            if(!CleanName(text,1,GuestNameMost,"A guest's name",guest.name,error)) return false;
            if(g.Get("here") && !Bool(g,"here",guest.here)) { error="here is true or false."; return false; }
            if(!GuestNamed(next,guest.name).empty()) { error=guest.name+" is on the guest list twice."; return false; }
            next.guests.push_back(guest);
        }
    }
    if((f=v.Get("consoles")) && !PartyConsoles(*f,"consoles",next.consoles,error)) return false;
    if((f=v.Get("gamemaster"))) {
        if(f->type!=web::Value::String || (!f->text.empty() && !KnownAddress(f->text))) {
            error=f->type==web::Value::String ? f->text+" isn't a console NetDisc360 knows." : "gamemaster is a console's address.";
            return false;
        }
        next.gamemaster=f->text;
    }
    if(!Whole(v,"teams",TeamsLeast,TeamsMost,next.teams,error) && !error.empty()) return false;
    if(!Whole(v,"idleOffMinutes",0,IdleOffMost,next.idleOffMinutes,error) && !error.empty()) return false;
    if((f=v.Get("games"))) {
        std::vector<std::string> games;
        if(!Strings(*f,games) || games.size()>PartyGamesMost) { error="games is a list of up to "+Number(PartyGamesMost)+" games' names."; return false; }
        next.games.clear();
        for(size_t i=0;i<games.size();++i) {
            std::string name;
            if(!CleanName(games[i],1,GameNameMost,"A game's name",name,error)) return false;
            bool twice=false;
            for(size_t k=0;k<next.games.size();++k) twice=twice || SameName(next.games[k],name);
            if(!twice) next.games.push_back(name);
        }
    }
    if((f=v.Get("phoneRelay"))) {
        if(f->type!=web::Value::String) { error="phoneRelay is the relay's address."; return false; }
        text=f->text;
        while(!text.empty() && (text.back()=='/' || text.back()==' ')) text.pop_back();
        while(!text.empty() && text[0]==' ') text.erase(0,1);
        if(!text.empty() && !relay::GoodUrl(text,error)) return false;
        next.phoneRelay=text;
    }
    // A new code for each party (and on asking), so last time's QR codes don't join this one.
    std::string code;
    if(Text(v,"phoneCode",code) && code!="new") { error="phoneCode is \"new\" (a new party code)."; return false; }
    if(!next.phoneRelay.empty()) {
        if(next.phoneKey.empty()) next.phoneKey=web::NewSecret();
        if(next.phoneCode.empty() || (next.active && !was.active) || code=="new") next.phoneCode=NewPartyCode();
    }
    if(Text(v,"balance",text)) {
        int b=-1;
        for(int k=0;k<BalanceCount;++k) if(text==BalanceNames[k]) b=k;
        if(b<0) { error="balance is random, wins or gamerscore."; return false; }
        next.balance=b;
    }
    if((f=v.Get("teamColours"))) {
        if(f->type!=web::Value::Array || f->items.size()>TeamsMost) { error="teamColours is a list of up to "+Number(TeamsMost)+" colours (0-"+Number(TeamColoursCount-1)+")."; return false; }
        std::vector<int> colours=next.teamColours;
        for(size_t i=0;i<f->items.size();++i) {
            const web::Value& c=f->items[i];
            if(c.type!=web::Value::Number || c.number!=int(c.number) || c.number<0 || c.number>=TeamColoursCount) { error="A team's colour is 0-"+Number(TeamColoursCount-1)+"."; return false; }
            colours[i]=int(c.number);
        }
        for(size_t i=0;i<f->items.size();++i)
            for(size_t k=0;k<colours.size();++k)
                if(k!=i && colours[k]==colours[i]) {
                    // Taken by another team: that one gets this one's old colour (a swap).
                    if(k<f->items.size()) { error="Two teams can't have the same colour."; return false; }
                    colours[k]=next.teamColours[i];
                }
        next.teamColours=colours;
    }
    for(int rule=0;rule<2;++rule) {
        const char* key=rule ? "apart" : "together";
        if(!(f=v.Get(key))) continue;
        std::vector<NamePair>& pairs=rule ? next.apart : next.together;
        if(f->type!=web::Value::Array || f->items.size()>PartyPairsMost) { error=std::string(key)+" is a list of up to "+Number(PartyPairsMost)+" pairs of guests' names."; return false; }
        pairs.clear();
        for(size_t i=0;i<f->items.size();++i) {
            std::vector<std::string> pair;
            if(!Strings(f->items[i],pair) || pair.size()!=2) { error=std::string(key)+" is a list of pairs of guests' names."; return false; }
            std::string a=GuestNamed(next,pair[0]), b=GuestNamed(next,pair[1]);
            if(a.empty() || b.empty()) { error=(a.empty() ? pair[0] : pair[1])+" isn't on the guest list."; return false; }
            if(SameName(a,b)) { error=a+" can't be kept "+(rule ? "apart from" : "together with")+" themselves."; return false; }
            pairs.push_back(std::make_pair(a,b));
        }
    }
    for(size_t i=0;i<next.together.size();++i)
        for(size_t k=0;k<next.apart.size();++k) {
            const NamePair& t=next.together[i], & a=next.apart[k];
            if((SameName(t.first,a.first) && SameName(t.second,a.second)) || (SameName(t.first,a.second) && SameName(t.second,a.first))) {
                error=t.first+" and "+t.second+" can't be kept together and apart at once."; return false;
            }
        }
    TidyParty(next);
    { std::lock_guard<std::mutex> hold(PartyLock); TheParty=next; }
    // The guests' stats: a party that ends counts for those who were here;
    // one that starts (or a guest who comes to it) notes their gamerscore,
    // so what they earn at it shows.
    {
        std::lock_guard<std::mutex> hold(StatsLock);
        long long now=(long long)time(NULL);
        if(was.active && !next.active) {
            for(size_t i=0;i<was.guests.size();++i) if(was.guests[i].here) { GuestStats& g=StatsOf(was.guests[i].name); ++g.parties; g.lastParty=now; }
            for(size_t i=0;i<GuestStatsList.size();++i) GuestStatsList[i].partyStart=-1;
        }
        if(next.active)
            for(size_t i=0;i<next.guests.size();++i)
                if(next.guests[i].here) { GuestStats& g=StatsOf(next.guests[i].name); if(g.partyStart<0) g.partyStart=g.gamerscore; }
    }
    // The games' title updates are compared on the party's consoles while
    // it's on, looked at again as it starts (or gets more consoles), so the
    // warning before Start on all is about them as they are.
    if(next.active!=was.active || (next.active && next.consoles!=was.consoles)) GamesChanged();
    if(next.active && (!was.active || next.consoles!=was.consoles)) {
        std::vector<Console*> consoles;
        for(size_t i=0;i<next.consoles.size();++i) consoles.push_back(ConsoleIfKnown(inet_addr(next.consoles[i].c_str())));
        Options o=Current();
        std::thread([consoles,o]() { LookTitleUpdatesNow(consoles,o,8); }).detach();
    }
    if(next.active && !was.active) {
        Log("LAN party %s started on the dashboard: %s, the Gamemaster console %s.",next.name.empty() ? "" : ("\""+next.name+"\"").c_str(),
            Count(int(next.consoles.size()),"console","consoles").c_str(),next.gamemaster.empty() ? "not chosen yet" : next.gamemaster.c_str());
        Event(EventInfo,"LAN party started%s%s",next.name.empty() ? "" : ": ",next.name.c_str());
    } else if(!next.active && was.active) {
        Log("LAN party ended on the dashboard.");
        Event(EventInfo,"LAN party ended");
    }
    Save();
    return true;
}

// The same team said to win again this soon is a double press.
enum { WinAgainSeconds = 60, PartyTextPointsMost = 16, PartyTextUsersMost = 48 };
// How strong each of here is for a fair draw (Party::balance): their wins
// this party, or their gamerscore (one not read yet: the others' average).
// Empty: drawn at random.
std::vector<double> Strengths(const Party& p, const std::vector<std::string>& here) {
    std::vector<double> out;
    if(p.balance==BalanceWins) {
        std::vector<std::pair<std::string,int> > points=PartyPoints(p);
        for(size_t i=0;i<here.size();++i) {
            double n=0;
            for(size_t k=0;k<points.size();++k) if(SameName(points[k].first,here[i])) n=points[k].second;
            out.push_back(n);
        }
    } else if(p.balance==BalanceGamerscore) {
        std::vector<GuestStats> stats=GuestStatsNow();
        double sum=0;
        int known=0;
        for(size_t i=0;i<here.size();++i) {
            double score=-1;
            for(size_t k=0;k<stats.size();++k) if(SameName(stats[k].name,here[i])) score=stats[k].gamerscore;
            out.push_back(score);
            if(score>=0) { sum+=score; ++known; }
        }
        for(size_t i=0;i<out.size();++i) if(out[i]<0) out[i]=known ? sum/known : 0;
    }
    return out;
}

// Who won the round: team t of the latest draw (Marcus 2026-11-02, points
// for the night), said by the Gamemaster on the dashboard or the console;
// t < 0 takes the last one said back. said: a sentence for the screens.
bool SayWinner(int t, const std::string& by, std::string& said, std::string& error) {
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    Party p=CurrentParty();
    if(t<0) {
        if(p.wins.empty()) { error="No round's winner was said yet."; return false; }
        RoundWin w=p.wins.back();
        { std::lock_guard<std::mutex> hold(PartyLock); if(!TheParty.wins.empty()) TheParty.wins.pop_back(); }
        Save();
        said=w.team+"'s win in round "+Number(w.round)+" is taken back.";
        Log("LAN party: %s (%s)",said.c_str(),by.c_str());
        return true;
    }
    if(!p.drawn || t>=int(p.drawnTeams.size())) { error="Draw the teams first, then say which one won."; return false; }
    RoundWin w;
    w.round=p.wins.empty() ? 1 : p.wins.back().round+1;
    w.game=p.game; w.team=TeamName(p.teamColours,t); w.players=p.drawnTeams[size_t(t)]; w.at=(long long)time(NULL);
    if(!p.wins.empty() && p.wins.back().players==w.players && w.at-p.wins.back().at<WinAgainSeconds) { error=w.team+"'s win is counted already."; return false; }
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        TheParty.wins.push_back(w);
        TidyParty(TheParty);
    }
    Save();
    std::string players;
    for(size_t i=0;i<w.players.size();++i) players+=(i ? (i+1==w.players.size() ? " and " : ", ") : "")+w.players[i];
    said=w.team+" won round "+Number(w.round)+(w.game.empty() ? std::string() : " ("+w.game+")")+": a point each for "+players+".";
    Log("LAN party: %s (%s)",said.c_str(),by.c_str());
    Event(EventInfo,"%s won round %d%s",w.team.c_str(),w.round,w.game.empty() ? "" : (" of "+w.game).c_str());
    PartyFeed("win","%s",said.c_str());
    return true;
}
// POST /api/party/winner {team}: team (0-3) of the latest draw won this round; -1 takes the last back.
void PartyWinner(const web::Value& v, web::Reply& out) {
    int team=-2;
    std::string error, said;
    if(!Whole(v,"team",-1,TeamsMost-1,team,error)) { out.Error(400,error.empty() ? "Send the team that won (0-3), or -1 to take the last back." : error); return; }
    if(!SayWinner(team,"on the dashboard",said,error)) { out.Error(400,error); return; }
    web::Json j;
    j.Open('{').Set("ok",true).Set("said",said).Close('}');
    out.body=j.Text();
}

// POST /api/party/raffle {teams, seed?}: draws teams from the guests who are
// here and seats them on the party's consoles; seed draws the same teams again.
std::atomic<unsigned> Draws(0);
void PartyRaffle(const web::Value& v, web::Reply& out) {
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    Party p=CurrentParty();
    std::string error, note;
    int teams=p.teams, seed=-1;
    if((!Whole(v,"teams",TeamsLeast,TeamsMost,teams,error) && !error.empty()) || (!Whole(v,"seed",0,0x7FFFFFFF,seed,error) && !error.empty())) { out.Error(400,error); return; }
    // Through 64 bits: the microseconds since the start outgrow an unsigned after 71 minutes.
    unsigned from=seed>=0 ? unsigned(seed) : unsigned(time(NULL))*2654435761u^unsigned((unsigned long long)(Now()*1e6))^(++Draws*40503u);
    std::vector<Team> drawn;
    Seats seats;
    std::vector<std::string> here=GuestsHere(p);
    std::vector<double> strength=Strengths(p,here);
    if(!Raffle(here,teams,p.together,p.apart,p.last,from,drawn,note,error,strength.empty() ? NULL : &strength) || !Seat(drawn,p.consoles,seats,error)) { out.Error(400,error); return; }
    int round;
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        TheParty.teams=teams; TheParty.drawn=true; TheParty.kept=false;
        TheParty.drawnTeams=drawn; TheParty.seats=seats; TheParty.note=note;
        TheParty.spin.steps.clear();  // Its teams aren't the ones drawn any more.
        round=TheParty.round+1;
    }
    Save();
    web::Json j;
    j.Open('{').Set("ok",true).Set("round",round).Key("teams");
    TeamsJson(j,drawn);
    j.Key("seats");
    SeatsJson(j,seats);
    j.Set("note",note).Close('}');
    out.body=j.Text();
    PushSeatProfilesSoon();
}

// The raffle wheel (see Spin in party.h): teams drawn as PartyRaffle draws
// them, or one guest picked, with every turn of the wheel planned, so the
// dashboard, the big screen and each console's NetDiscParty.xex show the
// same spin. From the dashboard (POST /api/party/spin) or the Gamemaster's
// console (PartySpinAsk). seed < 0: a new draw; teams 0: the party's.
// consoles: the ones it's for (NULL: the party's); any not in the party yet
// join it, and the teams are seated on these only. leadMs: how long before
// the wheel moves (longer while the consoles open the wheel, see OpenWheel).
bool StartSpin(bool pick, int teams, const std::string& title, int seed, const std::vector<std::string>* consoles, int leadMs,
               Spin& out, std::string& note, std::string& error, const std::vector<std::pair<std::string,int> >* among) {
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    Party p=CurrentParty();
    std::vector<std::string> on=consoles ? *consoles : p.consoles, joining;
    for(size_t i=0;i<on.size();++i) if(std::find(p.consoles.begin(),p.consoles.end(),on[i])==p.consoles.end()) joining.push_back(on[i]);
    // The Gamemaster's first, as the party has them.
    std::vector<std::string>::iterator host=std::find(on.begin(),on.end(),p.gamemaster);
    if(host!=on.end()) std::rotate(on.begin(),host,host+1);
    if(!pick && on.empty()) { error="Choose the consoles the wheel is for: tick the party's consoles first."; return false; }
    double now=Now();
    if(!p.spin.steps.empty() && (now-p.spin.at)*1000<p.spin.TotalMs()) { error="The wheel is still turning."; return false; }
    if(!teams) teams=p.teams;
    unsigned from=seed>=0 ? unsigned(seed) : unsigned(time(NULL))*2654435761u^unsigned((unsigned long long)(now*1e6))^(++Draws*40503u);
    std::vector<std::string> here=GuestsHere(p);
    Spin spin;
    std::vector<Team> drawn;
    Seats seats;
    note.clear();
    if(pick && among) {
        // One of these (games voted for), each as likely as its weight (votes).
        if(among->size()<2) { error="The wheel needs two choices at least."; return false; }
        std::vector<std::string> names;
        int total=0;
        for(size_t i=0;i<among->size();++i) { names.push_back((*among)[i].first); total+=std::max(1,(*among)[i].second); }
        int roll=int(std::mt19937(from)()%unsigned(total));
        size_t picked=0;
        for(;picked+1<among->size() && roll>=std::max(1,(*among)[picked].second);++picked) roll-=std::max(1,(*among)[picked].second);
        PlanPickSpin(names,picked,title,from,spin);
    } else if(pick) {
        if(here.size()<2) { error=here.empty() ? "No one is here yet: tick the guests who are here." : "Tick at least two guests who are here, so the wheel has a choice."; return false; }
        PlanPickSpin(here,std::mt19937(from)()%here.size(),title,from,spin);
    } else {
        std::vector<double> strength=Strengths(p,here);
        if(!Raffle(here,teams,p.together,p.apart,p.last,from,drawn,note,error,strength.empty() ? NULL : &strength) || !Seat(drawn,on,seats,error)) return false;
        PlanTeamSpin(drawn,from,spin);
        // Every party console has an entry, empty when no one plays on it.
        for(size_t i=0;i<p.consoles.size();++i)
            if(std::find(on.begin(),on.end(),p.consoles[i])==on.end()) seats.push_back(std::make_pair(p.consoles[i],Team()));
    }
    spin.leadMs=std::max<int>(leadMs,SpinLeadMs);
    // A new id for each spin, also after a restart (spins aren't kept).
    spin.id=std::max(unsigned(time(NULL)),p.spin.id+1);
    spin.at=now;
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        if(!pick) {
            TheParty.teams=teams; TheParty.drawn=true; TheParty.kept=false;
            TheParty.drawnTeams=drawn; TheParty.seats=seats; TheParty.note=note;
        }
        TheParty.spin=spin;
        TheParty.consoles.insert(TheParty.consoles.end(),joining.begin(),joining.end());
    }
    Save();
    out=spin;
    for(size_t i=0;i<joining.size();++i) Log("%s joins the LAN party for the wheel.",joining[i].c_str());
    if(pick && among) Log("The raffle wheel is picking one of %d games: %s",int(among->size()),title.c_str());
    else if(pick) Log("The raffle wheel is picking one of %d guests%s.",int(here.size()),title.empty() ? "" : (": "+title).c_str());
    else Log("The raffle wheel is drawing %d teams from %d guests.",teams,int(here.size()));
    PartyBusy();
    // Each guest's profile to the console they sit at, while the wheel turns.
    if(!pick) PushSeatProfilesSoon();
    return true;
}

std::string RunningGame(Console& c, const Options& o);

// Opens NetDiscParty.xex on a console from Aurora (its web server, as Start
// on all starts a game), putting this server's copy in the Xbox folder first
// when the console's isn't the same. how: "showing" when it shows the wheel
// already, "opened", or "copied and opened".
bool OpenWheel(Console& c, std::string& how, std::string& error) {
    if(ShowsWheel(c.text)) { how="showing"; return true; }
    Options o=Current();
    std::string folder=o.xboxFolder+"/"+WheelAppFolder;
    bool copied=false, placed;
    { std::lock_guard<std::mutex> hold(PartyAppLock); placed=PartyAppPut.count(c.text)>0; }
    // This build's app was put there already (in Aurora): no FTP. Otherwise
    // it's copied first, when Aurora's FTP answers; in a game it doesn't, so
    // the copy there from before is started (Aurora's web server starts it
    // from a game too): an older one makes way for this one by itself, back
    // in Aurora (see WheelUpdate), and is copied then.
    std::string ftpError;
    if(!WheelApp.empty() && !placed) {
        // Its own connection, closed before Aurora is asked to go.
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
        if(!ftp.Open()) ftpError=ftp.Error();
        else {
            ftp.MakeFolder(o.xboxFolder.c_str());
            ftp.MakeFolder(folder.c_str());
            int wrote=RefreshRemote(ftp,folder+"/default.xex",WheelApp);
            if(wrote<0) { error="Couldn't put the wheel on it: "+std::string(ftp.Error())+"."; return false; }
            copied=wrote>0;
            if(copied) XboxLog(c,"wrote the party wheel app to %s.",folder.c_str());
            std::lock_guard<std::mutex> hold(PartyAppLock);
            PartyAppPut.insert(c.text);
        }
        if(!ftpError.empty()) XboxLog(c,"Aurora's FTP doesn't answer (%s), so the party app already there is started.",ftpError.c_str());
    }
    std::string device=DevicePath(folder), why;
    if(device.empty()) { error="Aurora starts apps from the hard drive only, and the Xbox folder is "+o.xboxFolder+"."; return false; }
    if(!SafeSoon(c,StartWaitMost,why)) { error="Not now: "+why+". Try again in a moment."; return false; }
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,8);
    if(!aurora.Launch(device,"default.xex")) {
        error=aurora.Error()+".";
        if(!ftpError.empty()) error+=" Aurora's FTP didn't answer either ("+ftpError+"), so the party app couldn't be put on it: start it once from Aurora.";
        else if(WheelApp.empty()) error+=" (This server has no copy of the wheel app to put on it: copy the \"NetDisc360 Party\" folder into "+device+" by hand.)";
        XboxLog(c,"couldn't open the party wheel: %s",error.c_str());
        return false;
    }
    { std::lock_guard<std::mutex> hold(WheelSeenLock); WheelOpened[c.text]=Now(); }
    XboxLog(c,"opened the party wheel.");
    how=copied ? "copied and opened" : "opened";
    return true;
}

// The party's consoles that are on and don't show the party app (in a game
// or in Aurora), but from.
std::vector<Console*> PartyConsolesAway(const std::string& from) {
    Party p=CurrentParty();
    std::vector<Console*> known, out;
    for(size_t i=0;i<p.consoles.size();++i) {
        if(p.consoles[i]==from || ShowsWheel(p.consoles[i])) continue;
        Console* c=ConsoleIfKnown(inet_addr(p.consoles[i].c_str()));
        if(c) known.push_back(c);
    }
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t i=0;i<known.size();++i) if(!known[i]->offline && (known[i]->answers || known[i]->connections>0)) out.push_back(known[i]);
    return out;
}
std::vector<Console*> WheelToOpen(const std::string& from, bool all) {
    Party p=CurrentParty();
    Options o=Current();
    std::vector<Console*> candidates, out;
    // Only consoles that are on (one that's off, or never seen, can't open it).
    if(all) {
        std::vector<Console*> consoles=AllConsoles();
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<consoles.size();++i)
            if(!consoles[i]->offline && (consoles[i]->answers || consoles[i]->connections>0)) candidates.push_back(consoles[i]);
    } else {
        std::vector<Console*> known;
        for(size_t i=0;i<p.consoles.size();++i) { Console* c=ConsoleIfKnown(inet_addr(p.consoles[i].c_str())); if(c) known.push_back(c); }
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<known.size();++i) if(!known[i]->offline && (known[i]->answers || known[i]->connections>0)) candidates.push_back(known[i]);
    }
    std::vector<std::string> running(candidates.size());
    std::vector<std::thread> asks;
    for(size_t i=0;i<candidates.size();++i) {
        if(candidates[i]->text==from || ShowsWheel(candidates[i]->text)) { running[i]="-"; continue; }
        asks.push_back(std::thread([&running,&candidates,&o,i]() { running[i]=RunningGame(*candidates[i],o); }));
    }
    for(size_t i=0;i<asks.size();++i) asks[i].join();
    for(size_t i=0;i<candidates.size();++i) if(running[i].empty()) out.push_back(candidates[i]);
    return out;
}
void OpenWheels(const std::vector<Console*>& consoles) {
    for(size_t i=0;i<consoles.size();++i) {
        Console* c=consoles[i];
        std::thread([c]() {
            std::string how, error;
            if(!OpenWheel(*c,how,error)) XboxLog(*c,"couldn't open the party wheel: %s",error.c_str());
        }).detach();
    }
}

// A console's wheel app went back to Aurora to make way for this server's
// newer one (WheelUpdate): once Aurora is back, OpenWheel puts the new one
// there and starts it.
void ReopenWheel(const std::string& address) {
    Console* c=ConsoleIfKnown(inet_addr(address.c_str()));
    if(!c) return;
    {
        std::lock_guard<std::mutex> hold(WheelSeenLock);
        WheelSeen.erase(address);
        WheelUpdateAsked[address]=WheelBuild[address];
    }
    std::thread([c]() {
        Sleep(6000);
        std::string how, error;
        for(double until=Now()+60;;Sleep(3000)) {
            if(OpenWheel(*c,how,error)) { XboxLog(*c,"has the party wheel app of this build now."); return; }
            if(Now()>until) { XboxLog(*c,"couldn't put the newer party wheel app on it: %s",error.c_str()); return; }
        }
    }).detach();
}

namespace {
web::Value Field(web::Value::Type type) { web::Value v; v.type=type; return v; }
web::Value TextValue(const std::string& text) { web::Value v=Field(web::Value::String); v.text=text; return v; }
web::Value BoolValue(bool b) { web::Value v=Field(web::Value::Bool); v.boolean=b; return v; }
web::Value NumberValue(double n) { web::Value v=Field(web::Value::Number); v.number=n; return v; }
void Put(web::Value& object, const char* key, const web::Value& v) { object.fields.push_back(std::make_pair(std::string(key),v)); }
// The guest list as ChangeParty takes it, with name's here set (added, here, if it isn't on it).
web::Value GuestsValue(const Party& p, const std::string& name, bool here) {
    web::Value list=Field(web::Value::Array);
    bool found=false;
    for(size_t i=0;i<p.guests.size();++i) {
        web::Value g=Field(web::Value::Object);
        bool is=!name.empty() && SameName(p.guests[i].name,name);
        found=found || is;
        Put(g,"name",TextValue(p.guests[i].name));
        Put(g,"here",BoolValue(is ? here : p.guests[i].here));
        list.items.push_back(g);
    }
    if(!found && !name.empty()) {
        web::Value g=Field(web::Value::Object);
        Put(g,"name",TextValue(name)); Put(g,"here",BoolValue(here));
        list.items.push_back(g);
    }
    return list;
}
std::vector<std::string> Fields(const std::string& text) {
    std::vector<std::string> out;
    std::string line=text.substr(0,text.find_first_of("\r\n"));
    for(size_t from=0;from<=line.size();) {
        size_t tab=line.find('\t',from);
        if(tab==std::string::npos) tab=line.size();
        out.push_back(line.substr(from,tab-from));
        from=tab+1;
    }
    return out;
}
}

// A change to the party from a console's party screen (NetDiscParty.xex,
// PartyEditAsk): text is a command and its fields, tab-separated. Anyone
// joins (join <name>: on the guest list and here) or leaves (leave <name>);
// add <name> is the Gamemaster's join for someone else.
// The rest is the Gamemaster's, or anyone's while there is none, or while
// the Gamemaster's console doesn't show the party: gamemaster <address>
// (the party starts with it), here <name> <1|0>, console <address> <1|0>
// (one of the party's), teams <2-4>, colour <team 0-3> <colour 0-7>, start,
// openall (the party app opens on every console in Aurora, which join it).
// reopen: this console's app went back to Aurora for this server's newer
// one. "" or why not; said is a sentence for the screen.
// Saved parties (Marcus 2026-11-04): a party's setup saved, and started
// again later with one tap (see PartyPreset in party.h) ----------------------

// The party's setup as ChangeParty takes it: no rounds, teams drawn or seats.
std::string PresetSetup(const Party& p) {
    web::Json j;
    j.Open('{').Set("name",p.name).Key("theme").Open('{').Set("preset",p.theme.preset).Set("accent",p.theme.accent).Set("accent2",p.theme.accent2)
     .Set("person",p.theme.person).Set("age",p.theme.age).Close('}').Set("gamemaster",p.gamemaster).Key("consoles");
    NamesJson(j,p.consoles);
    j.Key("guests").Open('[');
    for(size_t i=0;i<p.guests.size();++i) j.Open('{').Set("name",p.guests[i].name).Set("here",p.guests[i].here).Close('}');
    j.Close(']').Set("teams",p.teams).Key("teamColours").Open('[');
    for(size_t i=0;i<p.teamColours.size();++i) j.Number(p.teamColours[i]);
    j.Close(']').Set("balance",BalanceNames[p.balance>=0 && p.balance<BalanceCount ? p.balance : 0]);
    for(int rule=0;rule<2;++rule) {
        const std::vector<NamePair>& pairs=rule ? p.apart : p.together;
        j.Key(rule ? "apart" : "together").Open('[');
        for(size_t i=0;i<pairs.size();++i) j.Open('[').String(pairs[i].first).String(pairs[i].second).Close(']');
        j.Close(']');
    }
    j.Set("idleOffMinutes",p.idleOffMinutes).Set("phoneRelay",p.phoneRelay).Key("games");
    NamesJson(j,p.games);
    return j.Close('}').Text();
}

// POST /api/party/presets {action, ...}: save {name, id?} (the party's setup
// now, as a new one, or in place of the one with that id or name); rename
// {id, name}; delete {id}; start {id, end?} (the party that's on ends first
// if end is true; its consoles NetDisc360 doesn't know any more are left out).
void PartyPresetsChange(const web::Value& v, web::Reply& out) {
    std::string action, id, name, error;
    Text(v,"action",action);
    Text(v,"id",id);
    if(action=="save" || action=="rename") {
        Text(v,"name",name);
        if(!CleanName(name,1,PartyNameMost,"The saved party's name",name,error)) { out.Error(400,error); return; }
    }
    std::string said;
    if(action=="save") {
        Party p=CurrentParty();
        std::string setup=PresetSetup(p);
        std::lock_guard<std::mutex> hold(PartyLock);
        PartyPreset* had=NULL;
        for(size_t i=0;i<PartyPresets.size() && !had;++i) if(PartyPresets[i].id==id || (id.empty() && SameName(PartyPresets[i].name,name))) had=&PartyPresets[i];
        if(!id.empty() && !had) { out.Error(404,"There's no such saved party."); return; }
        PartyPreset preset=had ? *had : PartyPreset();
        if(!had) {
            if(PartyPresets.size()>=PartyPresetsMost) { out.Error(409,"NetDisc360 keeps "+Number(PartyPresetsMost)+" saved parties at most: delete one first."); return; }
            preset.id=web::NewSecret().substr(0,12);
        }
        preset.name=name; preset.setup=setup; preset.saved=(long long)time(NULL);
        if(had) PartyPresets.erase(PartyPresets.begin()+(had-&PartyPresets[0]));
        PartyPresets.insert(PartyPresets.begin(),preset);
        said=had ? name+" is saved again, as the party is now." : name+" is saved: start it again with one tap.";
        id=preset.id;
    } else if(action=="rename" || action=="delete") {
        std::lock_guard<std::mutex> hold(PartyLock);
        size_t i=0;
        while(i<PartyPresets.size() && PartyPresets[i].id!=id) ++i;
        if(i==PartyPresets.size()) { out.Error(404,"There's no such saved party."); return; }
        for(size_t k=0;k<PartyPresets.size() && action=="rename";++k)
            if(k!=i && SameName(PartyPresets[k].name,name)) { out.Error(409,"There's a saved party called "+PartyPresets[k].name+" already."); return; }
        if(action=="rename") { said=PartyPresets[i].name+" is called "+name+" now."; PartyPresets[i].name=name; }
        else { said=PartyPresets[i].name+" is deleted."; PartyPresets.erase(PartyPresets.begin()+long(i)); }
    } else if(action=="start") {
        PartyPreset preset;
        {
            std::lock_guard<std::mutex> hold(PartyLock);
            size_t i=0;
            while(i<PartyPresets.size() && PartyPresets[i].id!=id) ++i;
            if(i==PartyPresets.size()) { out.Error(404,"There's no such saved party."); return; }
            preset=PartyPresets[i];
        }
        web::Value setup;
        if(!web::Parse(preset.setup,setup) || setup.type!=web::Value::Object) { out.Error(500,preset.name+" can't be read."); return; }
        bool end=false;
        Bool(v,"end",end);
        Party was=CurrentParty();
        if(was.active && !end) { out.Error(409,"A party is on: end it first, or start "+preset.name+" in its place."); return; }
        // Consoles it had that NetDisc360 doesn't know now are left out (a Gamemaster too).
        std::vector<std::string> gone;
        for(size_t i=0;i<setup.fields.size();++i) {
            web::Value& f=setup.fields[i].second;
            if(setup.fields[i].first=="consoles" && f.type==web::Value::Array)
                for(size_t k=f.items.size();k-->0;)
                    if(f.items[k].type!=web::Value::String || !KnownAddress(f.items[k].text)) { gone.push_back(f.items[k].text); f.items.erase(f.items.begin()+long(k)); }
            if(setup.fields[i].first=="gamemaster" && f.type==web::Value::String && !f.text.empty() && !KnownAddress(f.text)) {
                if(std::find(gone.begin(),gone.end(),f.text)==gone.end()) gone.push_back(f.text);
                f.text.clear();
            }
        }
        if(was.active) {
            web::Value stop=Field(web::Value::Object);
            Put(stop,"active",BoolValue(false));
            if(!ChangeParty(stop,error)) { out.Error(400,error); return; }
            Log("LAN party: ended, to start %s.",preset.name.c_str());
        }
        if(!ChangeParty(setup,error)) { out.Error(400,preset.name+" can't start: "+error); return; }
        web::Value go=Field(web::Value::Object);
        Put(go,"active",BoolValue(true));
        if(!ChangeParty(go,error)) { out.Error(400,error); return; }
        MakeProfilesSoon(AutoMakeDelaySeconds);
        Party p=CurrentParty();
        said=preset.name+" is on: "+Count(int(GuestsHere(p).size()),"player","players")+" here, "+Count(int(p.consoles.size()),"console","consoles")+
             (p.games.empty() ? std::string() : ", "+Count(int(p.games.size()),"game","games"))+".";
        if(!gone.empty()) {
            said+=" Left out (NetDisc360 doesn't know them now): ";
            for(size_t i=0;i<gone.size();++i) said+=(i ? ", " : "")+gone[i];
            said+=".";
        }
        Log("LAN party: %s started from its saved setup.",preset.name.c_str());
        PartyFeed("party","%s is on!",preset.name.c_str());
    } else { out.Error(400,"Send action save, rename, delete or start."); return; }
    Save();
    PartyNews();
    web::Json j;
    j.Open('{').Set("ok",true).Set("id",id).Set("said",said).Close('}');
    out.body=j.Text();
}

// Game vote (Marcus 2026-11-02): every player votes from their controller
// for the next game, among those every party console can start; the wheel
// then spins between the top picks (as likely as their votes), and the one
// it stops on starts on every party console (Start on all).
struct GameVote {
    unsigned id;                          // 0: none since the server started.
    bool open;
    std::vector<std::string> games;
    std::map<std::string,int> votes;      // By "console/controller": the game's index.
    double endsAt;                        // Now() when it closes by itself.
    std::string picked;                   // What the wheel stopped on, once it did.
    GameVote() : id(0), open(false), endsAt(0) {}
};
GameVote Vote;
std::mutex VoteLock;
enum { VoteGamesMost = 10, VoteSecondsLeast = 15, VoteSecondsMost = 300, VoteSecondsUsual = 60, VoteTopMost = 4 };
void PartyStart(const web::Value& v, web::Reply& out);
// Start on all with the game the vote picked (games running end: the vote asked for it).
void StartVoted(const std::string& game) {
    web::Value v=Field(web::Value::Object);
    Put(v,"game",TextValue(game));
    Put(v,"confirm",BoolValue(true));
    web::Reply out;
    PartyStart(v,out);
    if(out.status>=400) Log("LAN party: the voted game %s couldn't start: %s",game.c_str(),out.body.c_str());
}
// The games every party console can start (its tile or an installed copy),
// System Link games first, then by name.
std::vector<std::string> PartyGames(const Party& p) {
    std::vector<IsoFile> games;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList; }
    std::vector<Console*> consoles;
    for(size_t i=0;i<p.consoles.size();++i) { Console* c=ConsoleIfKnown(inet_addr(p.consoles[i].c_str())); if(c) consoles.push_back(c); }
    std::vector<std::pair<int,std::string> > out;
    if(consoles.empty()) return std::vector<std::string>();
    std::lock_guard<std::mutex> hold(ConsoleLock);
    for(size_t g=0;g<games.size();++g) {
        if(games[g].disc>1) continue;  // A game's other discs.
        bool all=true;
        for(size_t i=0;i<consoles.size() && all;++i) {
            const Console& c=*consoles[i];
            bool has=c.tiles.count(Lower(games[g].name))>0 || c.godTiles.count(Lower(games[g].name))>0;
            for(size_t k=0;k<c.installed.size() && !has && games[g].titleId;++k) has=c.installed[k].titleId==games[g].titleId && !c.installed[k].god;
            all=has;
        }
        if(!all) continue;
        std::string name=config::ToUtf8(WithoutIso(games[g].name));
        if(std::find_if(out.begin(),out.end(),[&name](const std::pair<int,std::string>& x) { return x.second==name; })!=out.end()) continue;
        out.push_back(std::make_pair(games[g].titleId && FindSystemLink(games[g].titleId) ? 0 : 1,name));
    }
    std::sort(out.begin(),out.end());
    std::vector<std::string> names;
    for(size_t i=0;i<out.size();++i) names.push_back(out[i].second);
    return names;
}
bool CloseVote(bool cancel, std::string& said, std::string& error);
// Opens a vote among the party's games (or those given); seconds until it closes by itself.
bool OpenVote(int seconds, const std::vector<std::string>* given, std::string& said, std::string& error) {
    Party p=CurrentParty();
    if(!p.active) { error="Start the party first."; return false; }
    std::vector<std::string> games=given ? *given : PartyGames(p);
    // Tonight's games, those of them every party console has (two at least, or every game there).
    if(!given && !p.games.empty()) {
        std::vector<std::string> tonight;
        for(size_t i=0;i<p.games.size();++i)
            for(size_t k=0;k<games.size();++k) if(SameName(games[k],p.games[i])) { tonight.push_back(games[k]); break; }
        if(tonight.size()>=2) games=tonight;
    }
    if(games.size()>VoteGamesMost) games.resize(VoteGamesMost);
    if(games.size()<2) { error=games.empty() ? "No game is on every party console yet, so there's nothing to vote for." : "Only "+games[0]+" is on every party console: start it with Start on all."; return false; }
    {
        std::lock_guard<std::mutex> hold(VoteLock);
        if(Vote.open) { error="A vote is on already."; return false; }
        Vote.id=std::max(unsigned(time(NULL)),Vote.id+1);
        Vote.open=true; Vote.games=games; Vote.votes.clear(); Vote.picked.clear();
        Vote.endsAt=Now()+seconds;
    }
    said="Vote for the next game: "+Count(int(games.size()),"game","games")+", "+Number(seconds)+" seconds.";
    Log("LAN party: a game vote opened (%s).",Count(int(games.size()),"game","games").c_str());
    PartyFeed("vote","Vote for the next game on your controller!");
    PartyNews();
    return true;
}
// A controller's vote (console/pad), for game index (-1: taken back).
bool CastVote(const std::string& console, int pad, int index, std::string& error) {
    {
        std::lock_guard<std::mutex> hold(VoteLock);
        if(!Vote.open) { error="The vote is over."; return false; }
        if(pad<0 || pad>3 || index<-1 || index>=int(Vote.games.size())) { error="That isn't a game of the vote."; return false; }
        std::string key=console+"/"+Number(pad);
        if(index<0) Vote.votes.erase(key); else Vote.votes[key]=index;
    }
    PartyBusy();
    PartyNews();
    return true;
}
void CloseVoteIfDue() {
    bool due;
    { std::lock_guard<std::mutex> hold(VoteLock); due=Vote.open && Now()>=Vote.endsAt; }
    std::string said, error;
    if(due && !CloseVote(false,said,error)) Log("LAN party: the game vote couldn't close: %s",error.c_str());
}
// The votes for each game of the vote now.
std::vector<int> VoteCounts(const GameVote& v) {
    std::vector<int> counts(v.games.size(),0);
    for(std::map<std::string,int>::const_iterator i=v.votes.begin();i!=v.votes.end();++i) if(i->second>=0 && size_t(i->second)<counts.size()) ++counts[size_t(i->second)];
    return counts;
}
// Closes the vote: the wheel spins between the top picks (no votes: all of
// them), and the game it stops on starts on every party console after.
bool CloseVote(bool cancel, std::string& said, std::string& error) {
    GameVote v;
    {
        std::lock_guard<std::mutex> hold(VoteLock);
        if(!Vote.open) { error="No vote is on."; return false; }
        Vote.open=false;
        v=Vote;
    }
    if(cancel) { said="The game vote is called off."; Log("LAN party: %s",said.c_str()); PartyNews(); return true; }
    std::vector<int> counts=VoteCounts(v);
    std::vector<std::pair<int,size_t> > ranked;
    for(size_t i=0;i<counts.size();++i) ranked.push_back(std::make_pair(-counts[i],i));
    std::stable_sort(ranked.begin(),ranked.end());
    std::vector<std::pair<std::string,int> > top;
    for(size_t i=0;i<ranked.size();++i) {
        if(top.size()>=VoteTopMost) break;
        if(ranked[0].first<0 && ranked[i].first==0) break;  // Games with no vote stay off the wheel when some got one.
        top.push_back(std::make_pair(v.games[ranked[i].second],-ranked[i].first));
    }
    if(top.size()==1) {
        // One game got every vote: no wheel, it starts.
        said=top[0].first+" won the vote.";
        { std::lock_guard<std::mutex> hold(VoteLock); Vote.picked=top[0].first; }
        PartyFeed("vote","%s",said.c_str());
        std::string game=top[0].first;
        std::thread([game]() { Sleep(3000); StartVoted(game); }).detach();
        return true;
    }
    Spin spin;
    std::string note;
    std::vector<Console*> others=WheelToOpen(std::string(),false);
    if(!StartSpin(true,0,"Which game?",-1,NULL,others.empty() ? int(SpinLeadMs) : int(OpenLeadMs),spin,note,error,&top)) return false;
    OpenWheels(others);
    std::string game=spin.wheel[size_t(spin.steps.back().segment)];
    { std::lock_guard<std::mutex> hold(VoteLock); Vote.picked=game; }
    said="The wheel picks the game from the top "+Number(int(top.size()))+".";
    Log("LAN party: the vote is over; %s",said.c_str());
    // Once the wheel stopped (and the screens cheered), the game starts everywhere.
    int wait=spin.TotalMs()+4000;
    std::thread([game,wait]() { Sleep(DWORD(wait)); PartyFeed("vote","The wheel picked %s",game.c_str()); StartVoted(game); }).detach();
    return true;
}
// POST /api/party/vote {action: open (seconds?), close or cancel}.
void PartyVote(const web::Value& v, web::Reply& out) {
    std::string action, error, said;
    int seconds=VoteSecondsUsual;
    if(!Text(v,"action",action) || (action!="open" && action!="close" && action!="cancel")) { out.Error(400,"Send action open, close or cancel."); return; }
    if(!Whole(v,"seconds",VoteSecondsLeast,VoteSecondsMost,seconds,error) && !error.empty()) { out.Error(400,error); return; }
    bool ok=action=="open" ? OpenVote(seconds,NULL,said,error) : CloseVote(action=="cancel",said,error);
    if(!ok) { out.Error(400,error); return; }
    web::Json j;
    j.Open('{').Set("ok",true).Set("said",said).Close('}');
    out.body=j.Text();
}
// The vote as the page reads it (party.vote), or null.
void VoteJson(web::Json& j) {
    std::lock_guard<std::mutex> hold(VoteLock);
    if(!Vote.id) { j.Null(); return; }
    std::vector<int> counts=VoteCounts(Vote);
    j.Open('{').Set("id",(long long)Vote.id).Set("open",Vote.open).Set("left",Vote.open ? std::max(0,int(Vote.endsAt-Now()+0.5)) : 0).Set("picked",Vote.picked).Key("games").Open('[');
    for(size_t i=0;i<Vote.games.size();++i) j.Open('{').Set("name",Vote.games[i]).Set("votes",counts[i]).Close('}');
    j.Close(']').Set("voters",int(Vote.votes.size())).Close('}');
}

// Join from a phone (relay/): while a party is on, NetDisc360 posts it to
// the relay every 3 seconds, as phones see it (names, teams, the vote,
// points, the feed; no addresses), and takes back what phones asked: a
// name to join with, or a vote. Each join gets its answer back to the phone
// on the next post. A party that ends is posted once more, as over.
enum { RelayEveryMs = 3000, RelaySoonMs = 300, RelayFeedMost = 6, RelaySeconds = 10 };  // Every 3 s: a night of it fits Cloudflare's free plan.
std::string PartyEdit(const std::string& peer, const std::string& text, std::string& said);
std::string RelayBody(const Party& p, const std::vector<std::string>& answers) {
    web::Json j;
    j.Open('{').Key("party").Open('{').Set("active",p.active).Set("name",p.name).Set("accent",p.theme.accent).Set("game",p.game).Set("round",p.round);
    j.Key("guests");
    NamesJson(j,GuestsHere(p));
    j.Key("teams").Open('[');
    if(p.drawn)
        for(size_t t=0;t<p.drawnTeams.size();++t) {
            std::string consoles;
            for(size_t s=0;s<p.seats.size();++s) {
                bool theirs=false;
                for(size_t m=0;m<p.seats[s].second.size() && !theirs;++m)
                    theirs=std::find(p.drawnTeams[t].begin(),p.drawnTeams[t].end(),p.seats[s].second[m])!=p.drawnTeams[t].end();
                if(!theirs) continue;
                Console* c=ConsoleIfKnown(inet_addr(p.seats[s].first.c_str()));
                consoles+=(consoles.empty() ? "" : ", ")+(c ? NameOf(*c) : p.seats[s].first);
            }
            const int colour=t<p.teamColours.size() ? p.teamColours[t] : 0;
            j.Open('{').Set("name",TeamName(p.teamColours,int(t))).Set("colour",TeamPalette[colour].fill).Set("console",consoles).Key("players");
            NamesJson(j,p.drawnTeams[t]);
            j.Close('}');
        }
    j.Close(']').Key("vote");
    {
        std::lock_guard<std::mutex> hold(VoteLock);
        if(!Vote.id) j.Null();
        else {
            std::vector<int> counts=VoteCounts(Vote);
            j.Open('{').Set("id",(long long)Vote.id).Set("open",Vote.open).Set("left",Vote.open ? std::max(0,int(Vote.endsAt-Now()+0.5)) : 0).Set("picked",Vote.picked).Key("games").Open('[');
            for(size_t i=0;i<Vote.games.size();++i) j.Open('{').Set("name",Vote.games[i]).Set("votes",counts[i]).Close('}');
            j.Close(']').Close('}');
        }
    }
    j.Key("points").Open('[');
    std::vector<std::pair<std::string,int> > points=PartyPoints(p);
    for(size_t i=0;i<points.size() && i<PartyTextPointsMost;++i) j.Open('{').Set("name",points[i].first).Set("points",points[i].second).Close('}');
    j.Close(']').Key("feed").Open('[');
    {
        std::lock_guard<std::mutex> hold(FeedLock);
        int n=0;
        for(std::deque<FeedItem>::const_reverse_iterator i=Feed.rbegin();i!=Feed.rend() && n<RelayFeedMost;++i,++n) j.Open('{').Set("text",i->text).Set("at",i->at).Close('}');
    }
    j.Close(']').Close('}').Key("answers").Open('[');
    for(size_t i=0;i<answers.size();++i) j.Raw(answers[i]);
    j.Close(']').Close('}');
    return j.Text();
}
// What a phone asked for (an item of the relay's asks), done; its answer, if it gets one.
std::string RelayAsk(const web::Value& ask) {
    std::string kind, phone, name, id;
    Text(ask,"kind",kind); Text(ask,"phone",phone); Text(ask,"id",id);
    if(phone.empty() || phone.size()>40) return std::string();
    Party p=CurrentParty();
    if(kind=="vote") {
        const web::Value* vote=ask.Get("vote"), * game=ask.Get("game");
        if(!vote || !game || vote->type!=web::Value::Number || game->type!=web::Value::Number) return std::string();
        { std::lock_guard<std::mutex> hold(VoteLock); if((double)Vote.id!=vote->number) return std::string(); }
        std::string error;
        if(!CastVote("phone "+phone.substr(0,12),0,int(game->number),error)) Log("LAN party: a phone's vote didn't count: %s",error.c_str());
        return std::string();
    }
    if(kind!="join" || !Text(ask,"name",name)) return std::string();
    std::string said, error=p.active ? PartyEdit("phone","join\t"+name,said) : std::string("The party hasn't started yet.");
    std::string listed=GuestNamed(CurrentParty(),name);
    if(error.empty()) {
        Log("LAN party: %s joined from a phone.",listed.c_str());
        std::lock_guard<std::mutex> hold(RelayLock);
        ++RelayNow.joins;
    }
    web::Json j;
    j.Open('{').Set("id",id).Set("phone",phone).Set("ok",error.empty()).Set("said",error.empty() ? said : error).Set("name",error.empty() ? listed : name).Close('}');
    return j.Text();
}
void RelayLoop() {
    std::vector<std::string> answers;
    std::string over;  // The code last posted as over (the party ended).
    std::string told;  // The problem last logged.
    std::string posted;  // The room posted to last: a new one starts over (its joins too).
    int failures=0;
    for(;;) {
        Party p=CurrentParty();
        const std::string room=p.phoneRelay+"/api/room/"+p.phoneCode+"/host";
        if(room!=posted) { std::lock_guard<std::mutex> hold(RelayLock); RelayNow=RelayState(); posted=room; }
        if(p.phoneRelay.empty() || p.phoneCode.empty() || (!p.active && over==room)) {
            Sleep(1000);
            continue;
        }
        int status=0;
        std::string reply, error;
        bool ok=relay::Post(room,p.phoneKey,RelayBody(p,answers),RelaySeconds,status,reply,error);
        web::Value v;
        const bool parsed=ok && web::Parse(reply,v) && v.type==web::Value::Object;
        if(ok && status!=200) {
            ok=false;
            std::string said;
            if(parsed) Text(v,"error",said);
            error=status==403 ? "Another NetDisc360 has this party code; make a new one." : "The relay answered HTTP "+Number(status)+(said.empty() ? "." : ": "+said);
        } else if(ok && !parsed) { ok=false; error="The relay's answer isn't one NetDisc360 understands. Is the address right?"; }
        {
            std::lock_guard<std::mutex> hold(RelayLock);
            RelayNow.ok=ok; RelayNow.error=ok ? std::string() : error;
            if(ok) RelayNow.at=Now();
        }
        if(!ok) {
            if(error!=told) { Log("LAN party: the phone page's relay %s: %s",p.phoneRelay.c_str(),error.c_str()); told=error; }
            ++failures;
            Sleep(DWORD(std::min(30000,RelayEveryMs<<std::min(failures,4))));
            continue;
        }
        if(failures || !told.empty()) { Log("LAN party: phones reach the party again through %s.",p.phoneRelay.c_str()); told.clear(); }
        failures=0;
        answers.clear();
        if(!p.active) over=room; else over.clear();
        const web::Value* asks=v.Get("asks");
        for(size_t i=0;asks && asks->type==web::Value::Array && i<asks->items.size();++i) {
            if(asks->items[i].type!=web::Value::Object) continue;
            std::string answer=RelayAsk(asks->items[i]);
            if(!answer.empty()) answers.push_back(answer);
        }
        // Asks done: the phones see the party as it is now, soon.
        Sleep(asks && asks->type==web::Value::Array && !asks->items.empty() ? RelaySoonMs : RelayEveryMs);
    }
}

// "This is your 4th LAN: 12345 G so far." for a guest who was at earlier
// LANs ("" for one who wasn't).
std::string Ordinal(int n) {
    int tens=n%100, ones=n%10;
    return Number(n)+(tens>=11 && tens<=13 ? "th" : ones==1 ? "st" : ones==2 ? "nd" : ones==3 ? "rd" : "th");
}
std::string EarlierLans(const std::string& name) {
    std::vector<GuestStats> stats=GuestStatsNow();
    for(size_t i=0;i<stats.size();++i) {
        const GuestStats& g=stats[i];
        if(!SameName(g.name,name) || g.parties<=0) continue;
        std::string out="This is your "+Ordinal(g.parties+1)+" LAN";
        if(g.gamerscore>=0) out+=": "+Number(g.gamerscore)+" G so far";
        else if(g.plays>0) out+=": "+Count(g.plays,"game","games")+" played so far";
        return out+".";
    }
    return std::string();
}
std::string PartyEdit(const std::string& peer, const std::string& text, std::string& said) {
    std::vector<std::string> f=Fields(text);
    PartyBusy();
    const std::string& what=f[0];
    Party p=CurrentParty();
    std::string error;
    web::Value change=Field(web::Value::Object);
    if(what=="reopen") { ReopenWheel(peer); said="Updating the party app."; return ""; }
    if(what=="vote") {
        // A controller's vote: vote <controller> <game index or -1>.
        int pad=f.size()>=3 ? atoi(f[1].c_str()) : -1, index=f.size()>=3 ? atoi(f[2].c_str()) : -2;
        return CastVote(peer,pad,index,error) ? "" : error;
    }
    if(what=="join" || what=="leave" || what=="add") {
        std::string name;
        if(f.size()<2 || !CleanName(f[1],1,GuestNameMost,"Your name",name,error)) return error.empty() ? "Type a name." : error;
        std::string listed=GuestNamed(p,name);
        // A user who isn't on this party's list yet (picked in the party
        // app, or typed): their name as the Users page has it.
        bool known=!listed.empty();
        if(listed.empty() && what!="leave") {
            std::lock_guard<std::mutex> hold(GuestLock);
            User* u=UserNamed(Users,name);
            if(u && !u->removed) { name=u->name; known=true; }
        }
        if(what=="leave") {
            if(listed.empty()) return name+" isn't on the guest list.";
            Put(change,"guests",GuestsValue(p,listed,false));
            if(!ChangeParty(change,error)) return error;
            said=listed+" left the party.";
            return "";
        }
        if(listed.empty() && p.guests.size()>=PartyGuestsMost) return "The guest list is full ("+Number(PartyGuestsMost)+" names).";
        if(what=="add" && !(p.gamemaster.empty() || p.gamemaster==peer || !ShowsWheel(p.gamemaster))) return "Only the Gamemaster's console adds players; join with A.";
        Put(change,"guests",GuestsValue(p,listed.empty() ? name : listed,true));
        if(!ChangeParty(change,error)) return error;
        if(what=="join") { std::lock_guard<std::mutex> hold(PartyLock); JoinedOn[Lower(listed.empty() ? name : listed)]=peer; }
        // Joined signed in to a profile of their own (join <name> <XUID> <gamertag>): theirs.
        if(what=="join" && f.size()>=3 && !f[2].empty()) AdoptGuestProfile(listed.empty() ? name : listed,strtoull(f[2].c_str(),NULL,16),f.size()>=4 ? f[3] : std::string(),peer);
        Log("%s joined the LAN party on %s.",(listed.empty() ? name : listed).c_str(),peer.c_str());
        MakeProfilesSoon(AutoMakeDelaySeconds);
        std::string who=listed.empty() ? name : listed;
        said=known ? "Welcome back, "+who+"!" : "Welcome, "+name+"!";
        // Welcome back with what they did at earlier LANs (Marcus 2026-11-02).
        std::string earlier=known ? EarlierLans(who) : std::string();
        if(!earlier.empty()) said+=" "+earlier;
        // Their profile kept elsewhere comes with the others once the wheel seats them.
        if(what=="join" && f.size()<3) {
            GuestProfile* r=NULL;
            std::vector<GuestProfile> records=GuestProfilesNow();
            r=GuestProfileNamed(records,who);
            if(r && !r->xuid.empty() && std::find(r->on.begin(),r->on.end(),peer)==r->on.end()) said+=" Your profile comes to your Xbox after the wheel.";
        }
        if(what=="join" || what=="add") PartyFeed("join","%s",listed.empty() ? (name+" joined the party").c_str() : said.c_str());
        return "";
    }
    bool master=p.gamemaster.empty() || p.gamemaster==peer || !ShowsWheel(p.gamemaster);
    if(!master) return "Only the Gamemaster's console sets up the party.";
    if(what=="gamemaster") {
        if(f.size()<2 || !KnownAddress(f[1])) return "Choose one of the consoles NetDisc360 knows.";
        Put(change,"gamemaster",TextValue(f[1]));
        web::Value consoles=Field(web::Value::Array);
        consoles.items.push_back(TextValue(f[1]));
        for(size_t i=0;i<p.consoles.size();++i) if(p.consoles[i]!=f[1]) consoles.items.push_back(TextValue(p.consoles[i]));
        Put(change,"consoles",consoles);
        Put(change,"active",BoolValue(true));
        if(!ChangeParty(change,error)) return error;
        Console* c=ConsoleIfKnown(inet_addr(f[1].c_str()));
        said=(c && !c->name.empty() ? c->name : f[1])+" is the Gamemaster.";
        return "";
    }
    if(what=="here") {
        std::string listed=f.size()>=3 ? GuestNamed(p,f[1]) : std::string();
        if(listed.empty()) return "That isn't a guest.";
        Put(change,"guests",GuestsValue(p,listed,f[2]=="1"));
        if(!ChangeParty(change,error)) return error;
        if(f[2]=="1") MakeProfilesSoon(AutoMakeDelaySeconds);
        return "";
    }
    if(what=="console") {
        if(f.size()<3 || !KnownAddress(f[1])) return "Choose one of the consoles NetDisc360 knows.";
        if(f[1]==p.gamemaster && f[2]!="1") return "The Gamemaster's console is always in the party.";
        web::Value consoles=Field(web::Value::Array);
        for(size_t i=0;i<p.consoles.size();++i) if(p.consoles[i]!=f[1]) consoles.items.push_back(TextValue(p.consoles[i]));
        if(f[2]=="1") consoles.items.push_back(TextValue(f[1]));
        Put(change,"consoles",consoles);
        return ChangeParty(change,error) ? "" : error;
    }
    if(what=="teams") {
        int n=f.size()>=2 ? atoi(f[1].c_str()) : 0;
        if(n<TeamsLeast || n>TeamsMost) return "Draw 2, 3 or 4 teams.";
        Put(change,"teams",NumberValue(n));
        return ChangeParty(change,error) ? "" : error;
    }
    if(what=="colour") {
        int t=f.size()>=3 ? atoi(f[1].c_str()) : -1, c=f.size()>=3 ? atoi(f[2].c_str()) : -1;
        if(t<0 || t>=TeamsMost || c<0 || c>=TeamColoursCount) return "That isn't a team's colour.";
        // Taken by another team: they swap.
        std::vector<int> colours=p.teamColours;
        for(size_t k=0;k<colours.size();++k) if(int(k)!=t && colours[k]==c) colours[k]=colours[t];
        colours[t]=c;
        web::Value list=Field(web::Value::Array);
        for(size_t k=0;k<colours.size();++k) list.items.push_back(NumberValue(colours[k]));
        Put(change,"teamColours",list);
        return ChangeParty(change,error) ? "" : error;
    }
    if(what=="start") {
        Put(change,"active",BoolValue(true));
        if(p.gamemaster.empty()) {
            Put(change,"gamemaster",TextValue(peer));
            web::Value consoles=Field(web::Value::Array);
            consoles.items.push_back(TextValue(peer));
            for(size_t i=0;i<p.consoles.size();++i) if(p.consoles[i]!=peer) consoles.items.push_back(TextValue(p.consoles[i]));
            Put(change,"consoles",consoles);
        }
        return ChangeParty(change,error) ? "" : error;
    }
    if(what=="winner") {
        int t=f.size()>=2 ? atoi(f[1].c_str()) : -2;
        if(t<-1 || t>=TeamsMost) return "That isn't a team.";
        return SayWinner(t,"on "+peer,said,error) ? "" : error;
    }
    if(what=="balance") {
        if(f.size()<2) return "Say random, wins or gamerscore.";
        Put(change,"balance",TextValue(f[1]));
        return ChangeParty(change,error) ? "" : error;
    }
    if(what=="voteopen") return OpenVote(f.size()>=2 && atoi(f[1].c_str())>=VoteSecondsLeast ? std::min<int>(VoteSecondsMost,atoi(f[1].c_str())) : int(VoteSecondsUsual),NULL,said,error) ? "" : error;
    if(what=="voteclose" || what=="votecancel") return CloseVote(what=="votecancel",said,error) ? "" : error;
    if(what=="backall") {
        // Back to the party on all (Marcus 2026-11-02): from a game too, which ends.
        std::vector<Console*> back=PartyConsolesAway(peer);
        OpenWheels(back);
        if(!back.empty()) Log("%s brought %s back to the party.",peer.c_str(),Count(int(back.size()),"console","consoles").c_str());
        said=back.empty() ? "Every party console that's on shows the party already." : "Bringing "+Count(int(back.size()),"console","consoles")+" back to the party.";
        return "";
    }
    if(what=="openall") {
        int opened=0;
        if(!OpenPartyEverywhere(peer,opened,error)) return error;
        said=opened ? "Opening the party on "+Count(opened,"more console","more consoles")+"." : "Every console that's on shows the party already.";
        return "";
    }
    return "NetDisc360 doesn't know that change ("+what+"); is it older than this app?";
}

// Opens the party app on every console that answers and is in Aurora
// (WheelToOpen), but from, and makes them the party's consoles; opened is
// how many it opens on.
bool OpenPartyEverywhere(const std::string& from, int& opened, std::string& error) {
    Party p=CurrentParty();
    std::vector<Console*> open=WheelToOpen(from,true);
    // The party's consoles: those it has, and every one that shows it or opens it now.
    std::vector<std::string> consoles=p.consoles;
    if(!from.empty() && std::find(consoles.begin(),consoles.end(),from)==consoles.end()) consoles.push_back(from);
    for(size_t i=0;i<open.size();++i) if(std::find(consoles.begin(),consoles.end(),std::string(open[i]->text))==consoles.end()) consoles.push_back(open[i]->text);
    {
        std::lock_guard<std::mutex> hold(WheelSeenLock);
        for(std::map<std::string,double>::const_iterator i=WheelSeen.begin();i!=WheelSeen.end();++i)
            if(Now()-i->second<WheelSeenSeconds && KnownAddress(i->first) && std::find(consoles.begin(),consoles.end(),i->first)==consoles.end()) consoles.push_back(i->first);
    }
    web::Value change=Field(web::Value::Object), list=Field(web::Value::Array);
    for(size_t i=0;i<consoles.size();++i) list.items.push_back(TextValue(consoles[i]));
    Put(change,"consoles",list);
    Put(change,"active",BoolValue(true));
    if(p.gamemaster.empty() && !from.empty()) Put(change,"gamemaster",TextValue(from));
    if(!ChangeParty(change,error)) return false;
    OpenWheels(open);
    opened=int(open.size());
    if(opened) Log("Opening the LAN party app on %s%s.",Count(opened,"console","consoles").c_str(),from.empty() ? "" : (" (asked on "+from+")").c_str());
    return true;
}

// POST /api/party/spin {kind: "teams" or "pick", teams?, title?, seed?,
// consoles?, open?, confirm?}: consoles are the ones the wheel is for (else
// the party's; any not in the party join it); open opens the wheel on them
// (OpenWheel), the wheel waiting OpenLeadMs for them before it turns. A
// console in a game would leave it, so that's asked first (409 with busy),
// unless confirm.
void PartySpin(const web::Value& v, web::Reply& out) {
    if(v.type!=web::Value::Object) { out.Error(400,"Send the spin as a JSON object."); return; }
    std::string error, kind="teams", title, note;
    int teams=0, seed=-1;
    if(Text(v,"kind",kind) && kind!="teams" && kind!="pick") { out.Error(400,"kind is teams or pick."); return; }
    if((!Whole(v,"teams",TeamsLeast,TeamsMost,teams,error) && !error.empty()) || (!Whole(v,"seed",0,0x7FFFFFFF,seed,error) && !error.empty())) { out.Error(400,error); return; }
    std::string typed;
    if(Text(v,"title",typed) && !CleanName(typed,0,SpinTitleMost,"The wheel's question",title,error)) { out.Error(400,error); return; }
    std::vector<std::string> consoles;
    const web::Value* given=v.Get("consoles");
    if(given && !PartyConsoles(*given,"consoles",consoles,error)) { out.Error(400,error); return; }
    bool open=false, confirm=false;
    Bool(v,"open",open);
    Bool(v,"confirm",confirm);
    Party p=CurrentParty();
    std::vector<std::string> opening=given ? consoles : p.consoles;
    if(open && opening.empty()) { out.Error(400,"Choose the consoles to open the wheel on: tick the party's consoles first."); return; }
    std::vector<Console*> found;
    if(open) {
        if(!p.spin.steps.empty() && (Now()-p.spin.at)*1000<p.spin.TotalMs()) { out.Error(400,"The wheel is still turning."); return; }
        for(size_t i=0;i<opening.size();++i) found.push_back(ConsoleIfKnown(inet_addr(opening[i].c_str())));
        if(!confirm) {
            Options o=Current();
            std::vector<std::string> running(found.size());
            std::vector<std::thread> asks;
            for(size_t i=0;i<found.size();++i)
                if(found[i] && !ShowsWheel(opening[i])) asks.push_back(std::thread([&running,&found,&o,i]() { running[i]=RunningGame(*found[i],o); }));
            for(size_t i=0;i<asks.size();++i) asks[i].join();
            web::Json j;
            j.Open('{').Key("busy").Open('[');
            int busy=0;
            for(size_t i=0;i<running.size();++i)
                if(!running[i].empty()) { j.Open('{').Set("address",opening[i]).Set("title",running[i]).Close('}'); ++busy; }
            j.Close(']');
            if(busy) {
                j.Set("error",busy==1 ? "A console is in a game, which it leaves to open the wheel." : "Some consoles are in a game, which they leave to open the wheel.").Close('}');
                out.status=409;
                out.body=j.Text();
                return;
            }
        }
    }
    Spin spin;
    if(!StartSpin(kind=="pick",teams,title,seed,given && kind=="teams" ? &consoles : NULL,open ? int(OpenLeadMs) : int(SpinLeadMs),spin,note,error)) { out.Error(400,error); return; }
    struct Result { bool ok; std::string how, error; };
    std::vector<Result> results(found.size());
    std::vector<std::thread> opens;
    for(size_t i=0;i<found.size();++i) opens.push_back(std::thread([&results,&found,i]() {
        Result& r=results[i];
        r.ok=false;
        if(!found[i]) r.error="That console hasn't used NetDisc360 since it started.";
        else r.ok=OpenWheel(*found[i],r.how,r.error);
    }));
    for(size_t i=0;i<opens.size();++i) opens[i].join();
    web::Json j;
    j.Open('{').Set("ok",true).Key("spin");
    SpinJson(j,spin);
    j.Set("note",note);
    if(open) {
        j.Key("opened").Open('[');
        for(size_t i=0;i<results.size();++i) j.Open('{').Set("address",opening[i]).Set("ok",results[i].ok).Set("how",results[i].how).Set("error",results[i].error).Close('}');
        j.Close(']');
    }
    j.Close('}');
    out.body=j.Text();
}

std::string ProfilesFolder(const Options& o);
// The users as the party app lists them to pick from (see PartyText).
struct PartyUserLine { std::string name, gamertag, xuid, where, from; int gamerscore; long long last; };
std::vector<PartyUserLine> PartyUsers(const std::string& address, const std::function<std::string(const std::string&)>& nameOf) {
    Options o=Current();
    std::vector<User> users;
    std::vector<GuestProfile> records;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        users=Users; records=GuestProfiles;
    }
    std::vector<PartyUserLine> out;
    for(size_t i=0;i<users.size();++i) {
        const User& u=users[i];
        if(u.removed) continue;
        GuestProfile* p=GuestProfileNamed(records,u.name);
        PartyUserLine l;
        l.name=u.name; l.gamerscore=u.gamerscore; l.last=u.lastParty;
        l.xuid=p && !p->xuid.empty() ? p->xuid : u.xuid;
        l.gamertag=p && !p->xuid.empty() ? p->gamertag : u.gamertag;
        if(l.xuid.empty()) l.where="new";
        else if(p && std::find(p->on.begin(),p->on.end(),address)!=p->on.end()) l.where="here";
        else if(p && !p->on.empty()) { l.where="console"; l.from=nameOf(p->playedOn.empty() || std::find(p->on.begin(),p->on.end(),p->playedOn)==p->on.end() ? p->on[0] : p->playedOn); }
        else l.where=ProfileCopies(KitPath(ProfilesFolder(o),l.xuid)).empty() ? "new" : "pc";
        out.push_back(l);
    }
    std::stable_sort(out.begin(),out.end(),[](const PartyUserLine& a, const PartyUserLine& b) {
        if(a.last!=b.last) return a.last>b.last;
        return Lower(a.name)<Lower(b.name);
    });
    if(out.size()>PartyTextUsersMost) out.resize(PartyTextUsersMost);
    return out;
}

// The party as NetDiscParty.xex reads it (see party/state.h): one line for
// each thing, its fields after a tab. Names never hold a tab or a line end
// (CleanName). address is the console that asks: its own name and seats.
std::string PartyText(unsigned long long version, const std::string& address) {
    Party p=CurrentParty();
    std::map<std::string,std::string> names;
    {
        std::vector<Console*> consoles=AllConsoles();
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t i=0;i<consoles.size();++i) names[consoles[i]->text]=consoles[i]->name;
    }
    // A console with no name read is "Console 2", by its place in the party.
    auto nameOf=[&](const std::string& ip) -> std::string {
        std::map<std::string,std::string>::const_iterator n=names.find(ip);
        if(n!=names.end() && !n->second.empty()) return n->second;
        size_t at=std::find(p.consoles.begin(),p.consoles.end(),ip)-p.consoles.begin();
        return at<p.consoles.size() ? "Console "+Number(int(at)+1) : std::string("This Xbox");
    };
    std::string t="netdisc-party\t1\nversion\t"+Number((long long)version)+"\n";
    auto line=[&t](const char* key, const std::vector<std::string>& fields) {
        t+=key;
        for(size_t i=0;i<fields.size();++i) { t+='\t'; t+=fields[i]; }
        t+='\n';
    };
    line("console",{nameOf(address),address,address==p.gamemaster ? "1" : "0"});
    // This server's build, and whether this console's app should make way for its newer one.
    line("build",{Number((long long)NETDISC_BUILD_STAMP),NETDISC_COMMIT,NETDISC_VERSION,WheelUpdate(address) ? "1" : "0"});
    line("party",{p.active ? "1" : "0",PartyTitle(p),PartyLine(p),p.theme.preset});
    line("colours",{p.theme.accent,p.theme.accent2});
    if(!p.gamemaster.empty()) line("gamemaster",{nameOf(p.gamemaster),p.gamemaster});
    line("teams",{Number(p.teams)});
    line("balance",{BalanceNames[p.balance]});
    // The game vote: its id, open (1) or over, seconds left, what it picked;
    // each game with its votes; and this console's controllers' votes.
    {
        std::lock_guard<std::mutex> hold(VoteLock);
        if(Vote.id) {
            std::vector<int> counts=VoteCounts(Vote);
            line("vote",{Number((long long)Vote.id),Vote.open ? "1" : "0",Number(Vote.open ? std::max(0,int(Vote.endsAt-Now()+0.5)) : 0),Vote.picked});
            for(size_t i=0;i<Vote.games.size();++i) line("votegame",{Vote.games[i],Number(counts[i])});
            for(int pad=0;pad<4;++pad) {
                std::map<std::string,int>::const_iterator mine=Vote.votes.find(address+"/"+Number(pad));
                if(mine!=Vote.votes.end()) line("myvote",{Number(pad),Number(mine->second)});
            }
        }
    }
    // Readiness: how many of the party's consoles are ready, and the first thing in the way.
    if(!p.consoles.empty()) {
        int ready=0;
        std::string first;
        for(size_t i=0;i<p.consoles.size();++i) {
            std::vector<std::string> problems=NotReady(p,p.consoles[i]);
            if(problems.empty()) ++ready;
            else if(first.empty()) first=nameOf(p.consoles[i])+": "+problems[0];
        }
        line("ready",{Number(ready),Number(int(p.consoles.size())),first});
    }
    // The night's points (most first) and rounds won.
    {
        std::vector<std::pair<std::string,int> > points=PartyPoints(p);
        for(size_t i=0;i<points.size() && i<PartyTextPointsMost;++i) line("points",{points[i].first,Number(points[i].second)});
        if(!p.wins.empty()) line("won",{Number(p.wins.back().round),p.wins.back().team,p.wins.back().game});
    }
    {
        std::string job=PartyAppJobFor(address);
        if(!job.empty()) line("makeprofiles",{job});
    }
    // The colours a team can have (index, name, fill, bright, dark text), and each team's.
    for(int i=0;i<TeamColoursCount;++i)
        line("palette",{Number(i),TeamPalette[i].name,TeamPalette[i].fill,TeamPalette[i].bright,TeamPalette[i].darkInk ? "1" : "0"});
    {
        std::vector<std::string> colours;
        for(size_t i=0;i<p.teamColours.size();++i) colours.push_back(Number(p.teamColours[i]));
        line("teamcolours",colours);
    }
    std::vector<std::string> here=GuestsHere(p);
    line("here",here);
    // The whole guest list (kept from party to party): here or not, the
    // gamerscore (-1: not read), and whether they joined on this console.
    {
        std::vector<GuestStats> stats=GuestStatsNow();
        std::map<std::string,std::string> joined;
        { std::lock_guard<std::mutex> hold(PartyLock); joined=JoinedOn; }
        for(size_t i=0;i<p.guests.size();++i) {
            int score=-1;
            for(size_t k=0;k<stats.size();++k) if(SameName(stats[k].name,p.guests[i].name)) score=stats[k].gamerscore;
            std::map<std::string,std::string>::const_iterator j=joined.find(Lower(p.guests[i].name));
            line("guest",{p.guests[i].here ? "1" : "0",p.guests[i].name,Number(score),j!=joined.end() && j->second==address ? "1" : "0"});
        }
    }
    // The users (the Users page, shared between computers by the sync), for
    // a player to pick their own when joining (Marcus 2026-11-05): name,
    // gamertag ("" before their profile is made), XUID, gamerscore (-1: not
    // read), and where their profile is for this console: here, on another
    // console (named), a copy kept on this computer (pc), or none yet (new).
    // Those at a party latest first. A profile that isn't here comes with the
    // others once the wheel seats them (PushSeatProfiles).
    for(const PartyUserLine& u : PartyUsers(address,nameOf)) line("user",{u.name,u.gamertag,u.xuid,Number(u.gamerscore),u.where,u.from});
    // The consoles NetDisc360 knows, for the Gamemaster to choose from:
    // address, name, what it does (wheel, aurora, game or off) and whether
    // it's one of the party's.
    {
        std::vector<Console*> consoles=AllConsoles();
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            std::string state;
            {
                std::lock_guard<std::mutex> hold(ConsoleLock);
                if(c.Forgotten()) continue;
                state=c.offline ? "off" : c.connections>0 && !c.mounted.empty() && !c.inAurora ? "game" : c.answers || c.connections>0 ? "aurora" : "off";
            }
            if(ShowsWheel(c.text)) state="wheel";
            // Named as Aurora calls it, else by its address (to tell them apart).
            std::map<std::string,std::string>::const_iterator n=names.find(c.text);
            line("known",{c.text,n!=names.end() && !n->second.empty() ? n->second : std::string(c.text),state,std::find(p.consoles.begin(),p.consoles.end(),std::string(c.text))!=p.consoles.end() ? "1" : "0"});
        }
    }
    if(!p.spin.steps.empty()) {
        const Spin& s=p.spin;
        line("spin",{Number((long long)s.id),s.kind,Number((long long)((Now()-s.at)*1000)),Number(s.leadMs),Number(s.pauseMs),s.title});
        line("wheel",s.wheel);
        for(size_t i=0;i<s.steps.size();++i) {
            char to[32]; _snprintf_s(to,sizeof(to),_TRUNCATE,"%.3f",s.steps[i].to);
            line("step",{Number(s.steps[i].segment),Number(s.steps[i].team),to,Number(s.steps[i].ms)});
        }
    }
    if(p.drawn && !p.drawnTeams.empty()) {
        line("round",{Number(p.round+(p.kept ? 0 : 1)),p.kept ? "1" : "0"});
        for(size_t i=0;i<p.drawnTeams.size();++i) line("team",p.drawnTeams[i]);
        for(size_t i=0;i<p.seats.size();++i) {
            std::vector<std::string> fields={p.seats[i].first,nameOf(p.seats[i].first)};
            fields.insert(fields.end(),p.seats[i].second.begin(),p.seats[i].second.end());
            line("seat",fields);
        }
        // Who signed in on this console already (PartySignIn): the seat, the controller and the gamertag.
        std::lock_guard<std::mutex> hold(PartyLock);
        std::vector<const PartySignInRecord*> signedIn=SignedIn(p,address);
        for(size_t i=0;i<signedIn.size();++i) if(signedIn[i]) line("signin",{Number(int(i)),Number(signedIn[i]->controller),signedIn[i]->gamertag});
    }
    // This console's guest profiles on their way (PushSeatProfiles): state, done, total, whose now, note.
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        std::map<std::string,SeatProfiles>::const_iterator to=SeatPushes.find(address);
        if(to!=SeatPushes.end()) line("profiles",{to->second.state,Number(to->second.done),Number(to->second.total),to->second.now,to->second.note});
    }
    return t;
}

// POST /api/party/keep: the teams drawn are this round's, and the next
// raffle doesn't draw them again.
bool KeepTeams(int& round, std::string& error) {
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        if(!TheParty.drawn || TheParty.drawnTeams.empty()) { error="Draw the teams first."; return false; }
        if(!TheParty.kept) { TheParty.last=TheParty.drawnTeams; TheParty.kept=true; ++TheParty.round; }
        round=TheParty.round;
    }
    Save();
    return true;
}

// POST /api/party/seats {seats: {address: [names]}}: seats changed by hand
// (a swap): the party's consoles, each once, up to SeatsPerConsole guests
// who are here on each, each guest once. A console left out gets no one.
bool ChangeSeats(const web::Value& v, std::string& error) {
    const web::Value* given=v.Get("seats");
    if(!given || given->type!=web::Value::Object) { error="Send seats: the guests on each console, by its address."; return false; }
    std::lock_guard<std::mutex> changing(PartyChangeLock);
    Party p=CurrentParty();
    std::vector<std::string> here=GuestsHere(p), seen, listed;
    Seats seats;
    for(size_t i=0;i<p.consoles.size();++i) seats.push_back(std::make_pair(p.consoles[i],Team()));
    for(size_t f=0;f<given->fields.size();++f) {
        const std::string& address=given->fields[f].first;
        size_t at=std::find(p.consoles.begin(),p.consoles.end(),address)-p.consoles.begin();
        if(at==p.consoles.size()) { error=address+" isn't one of the party's consoles."; return false; }
        // The JSON can name a console twice, which would seat more than SeatsPerConsole on it.
        if(std::find(listed.begin(),listed.end(),address)!=listed.end()) { error=address+" is listed twice."; return false; }
        listed.push_back(address);
        std::vector<std::string> names;
        if(!Strings(given->fields[f].second,names)) { error="Each console's seats are a list of guests' names."; return false; }
        if(names.size()>SeatsPerConsole) { error="Up to "+Number(SeatsPerConsole)+" play on one console (split-screen)."; return false; }
        for(size_t i=0;i<names.size();++i) {
            std::string name=GuestNamed(p,names[i]);
            bool isHere=false;
            for(size_t k=0;k<here.size() && !isHere;++k) isHere=SameName(here[k],names[i]);
            if(name.empty() || !isHere) { error=names[i]+" isn't a guest who is here."; return false; }
            for(size_t k=0;k<seen.size();++k) if(SameName(seen[k],name)) { error=name+" has two seats."; return false; }
            seen.push_back(name);
            seats[at].second.push_back(name);
        }
    }
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        TheParty.seats=seats;
        if(!TheParty.drawn) { TheParty.drawn=true; TheParty.kept=false; TheParty.drawnTeams.clear(); TheParty.note.clear(); }
    }
    Save();
    return true;
}

// The consoles a party command is for: those the page names (consoles),
// else the party's; the Gamemaster's first.
bool CommandConsoles(const web::Value& v, std::vector<std::string>& out, std::string& error) {
    Party p=CurrentParty();
    const web::Value* given=v.Get("consoles");
    if(given) { if(!PartyConsoles(*given,"consoles",out,error)) return false; }
    else out=p.consoles;
    if(out.empty()) { error="Choose the Gamemaster console and tick the party's consoles first."; return false; }
    std::vector<std::string>::iterator host=std::find(out.begin(),out.end(),p.gamemaster);
    if(host!=out.end()) std::rotate(out.begin(),host,host+1);
    return true;
}

// A game a console runs, by the path Aurora's web server gives: its tile's
// or its installed copy's game, else the folder it's in.
std::string RunningName(const Console& c, const Options& o, const std::string& path) {
    size_t cut=path.rfind('\\');
    std::string folder=cut==std::string::npos ? path : path.substr(0,cut);
    std::string listed;
    DWORD titleId=0;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(std::map<std::string,std::string>::const_iterator t=c.tiles.begin();t!=c.tiles.end() && listed.empty();++t)
            if(!_stricmp(DevicePath(o.xboxFolder+"/"+t->second).c_str(),folder.c_str())) listed=t->first;
        for(size_t i=0;i<c.installed.size() && !titleId;++i)
            if(!_stricmp(DevicePath(c.installed[i].path.substr(0,c.installed[i].path.rfind('/'))).c_str(),folder.c_str())) titleId=c.installed[i].titleId;
    }
    {
        std::lock_guard<std::mutex> hold(GamesListLock);
        for(size_t i=0;i<GamesList.size();++i)
            if((!listed.empty() && Lower(GamesList[i].name)==listed) || (titleId && GamesList[i].titleId==titleId)) return config::ToUtf8(WithoutIso(GamesList[i].name));
    }
    cut=folder.rfind('\\');
    return cut==std::string::npos ? folder : folder.substr(cut+1);
}

// What console c runs when it isn't Aurora: its NetISO game, or what Aurora's
// web server names (a game installed on it, say). "" in Aurora, or when that
// can't be told: whether Aurora's web server answers during a game isn't
// known (it doesn't always), so then only a NetISO game shows.
std::string RunningGame(Console& c, const Options& o) {
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(c.connections>0 && !c.mounted.empty() && !c.inAurora) return c.game.empty() ? config::ToUtf8(WithoutIso(c.mounted)) : c.game;
    }
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
    std::string path;
    if(!aurora.Title(path) || path.empty()) return std::string();
    std::string lower=Lower(path);
    if(lower.size()>=11 && !lower.compare(lower.size()-11,11,"\\aurora.xex")) return std::string();
    return RunningName(c,o,path);
}

// The title updates of a game on consoles, for Start on all's answer: the one
// each console that was read applies ("none" for none), the newest any of
// them has, whether they differ, and the consoles whose title updates were
// never read (unread), so left out.
void UpdatesJson(web::Json& j, const IsoFile& game, const std::vector<std::string>& addresses) {
    std::vector<ConsoleUpdates> consoles=UpdatesOf(addresses);  // u points into it.
    GameUpdates u=JudgeUpdates(game.titleId,game.mediaId,consoles);
    j.Key("titleUpdates").Open('{').Set("mismatch",u.mismatch).Key("byConsole").Open('{');
    for(size_t i=0;i<u.inUse.size();++i) j.Set(u.inUse[i].first.c_str(),u.inUse[i].second ? UpdateName(*u.inUse[i].second) : std::string("none"));
    j.Close('}').Set("newest",u.newest ? UpdateName(*u.newest) : std::string()).Key("unread").Open('[');
    for(size_t i=0;i<addresses.size();++i) {
        bool read=false;
        for(size_t k=0;k<u.inUse.size() && !read;++k) read=u.inUse[k].first==addresses[i];
        if(!read) j.String(addresses[i]);
    }
    j.Close(']').Close('}');
}

// POST /api/party/start {game, consoles?, confirm?}: Start on all. The same
// game on every party console (or those named), the Gamemaster's first,
// then the others at once; each from its installed copy if it has one (an
// extracted one), else its tile. A console in a game would leave it, so
// without confirm the answer is 409 with the busy consoles, for the page to
// ask once and send again with confirm. The consoles' title updates are
// looked at first (at once with that), for the answer's warning.
void PartyStart(const web::Value& v, web::Reply& out) {
    std::string name, error;
    if(!Text(v,"game",name)) { out.Error(400,"Send the game."); return; }
    IsoFile game;
    if(!LibraryGame(name,game)) { out.Error(400,"That game isn't in your folders any more."); return; }
    std::vector<std::string> addresses;
    if(!CommandConsoles(v,addresses,error)) { out.Error(400,error); return; }
    bool confirm=false;
    Bool(v,"confirm",confirm);
    Options o=Current();
    std::vector<Console*> consoles;
    for(size_t i=0;i<addresses.size();++i) consoles.push_back(ConsoleIfKnown(inet_addr(addresses[i].c_str())));
    std::thread updates([&consoles,&o]() { LookTitleUpdatesNow(consoles,o,4); });
    if(!confirm) {
        std::vector<std::string> running(consoles.size());
        std::vector<std::thread> asks;
        for(size_t i=0;i<consoles.size();++i)
            if(consoles[i]) asks.push_back(std::thread([&running,&consoles,&o,i]() { running[i]=RunningGame(*consoles[i],o); }));
        for(size_t i=0;i<asks.size();++i) asks[i].join();
        updates.join();
        web::Json j;
        j.Open('{').Key("busy").Open('[');
        int busy=0;
        for(size_t i=0;i<running.size();++i)
            if(!running[i].empty()) { j.Open('{').Set("address",addresses[i]).Set("title",running[i]).Close('}'); ++busy; }
        j.Close(']');
        if(busy) {
            j.Set("error",busy==1 ? "A console is in a game, which it leaves to start this one." : "Some consoles are in a game, which they leave to start this one.").Close('}');
            out.status=409;
            out.body=j.Text();
            return;
        }
    } else updates.join();
    // The same copy on every console (Marcus 2026-11-02): when some have it
    // installed and others don't, all start the network copy (its tile),
    // the very same disc for everyone.
    std::string copy=SameCopy(consoles,game);
    const bool preferInstalled=copy!="tile";
    if(copy=="tile") Log("Start on all: %s is installed on some of the consoles only, so every console starts the copy on this PC (the same one).",WithoutIso(game.name).c_str());
    struct Result { bool ok; std::string how, error; };
    std::vector<Result> results(consoles.size());
    auto start=[&results,&consoles,&game,preferInstalled](size_t i) {
        Result& r=results[i];
        r.ok=false;
        if(!consoles[i]) r.error="That console hasn't used NetDisc360 since it started.";
        else r.ok=StartOn(*consoles[i],game,preferInstalled,r.how,r.error);
    };
    start(0);
    std::vector<std::thread> starts;
    for(size_t i=1;i<consoles.size();++i) starts.push_back(std::thread(start,i));
    for(size_t i=0;i<starts.size();++i) starts[i].join();
    int started=0;
    web::Json j;
    j.Open('{').Set("ok",true).Key("results").Open('[');
    for(size_t i=0;i<results.size();++i) {
        j.Open('{').Set("address",addresses[i]).Set("ok",results[i].ok).Set("how",results[i].how).Set("error",results[i].error).Close('}');
        started+=results[i].ok;
    }
    j.Close(']').Set("copy",copy);
    UpdatesJson(j,game,addresses);
    j.Close('}');
    out.body=j.Text();
    if(started) {
        { std::lock_guard<std::mutex> hold(PartyLock); TheParty.game=config::ToUtf8(WithoutIso(game.name)); }
        Save();
        PartyFeed("game","%s started on %s",config::ToUtf8(WithoutIso(game.name)).c_str(),Count(started,"console","consoles").c_str());
    }
    Log("Start on all: %s started on %d of %s.",WithoutIso(game.name).c_str(),started,Count(int(results.size()),"console","consoles").c_str());
    Event(EventPlay,"%s started on %d of %s (Start on all)",WithoutIso(game.name).c_str(),started,Count(int(results.size()),"console","consoles").c_str());
}

// POST /api/party/power {action, consoles?}: Back to Aurora on all (aurora),
// Back to the party on all (party: the party app, from a game too) or Turn
// off all (off), on the party's consoles (or those named) at once.
void PartyPower(const web::Value& v, web::Reply& out) {
    std::string action, error;
    if(!Text(v,"action",action) || (action!="aurora" && action!="off" && action!="party")) { out.Error(400,"Send action aurora, party or off."); return; }
    std::vector<std::string> addresses;
    if(!CommandConsoles(v,addresses,error)) { out.Error(400,error); return; }
    std::vector<std::string> errors(addresses.size());
    std::vector<char> done(addresses.size(),0);
    std::vector<std::thread> threads;
    for(size_t i=0;i<addresses.size();++i)
        threads.push_back(std::thread([&addresses,&errors,&done,&action,i]() {
            Console* c=AskedConsole(addresses[i],errors[i]);
            std::string how;
            done[i]=c && (action=="party" ? OpenWheel(*c,how,errors[i]) : PowerOn(*c,action,errors[i]));
        }));
    for(size_t i=0;i<threads.size();++i) threads[i].join();
    web::Json j;
    j.Open('{').Key("results").Open('[');
    for(size_t i=0;i<addresses.size();++i) j.Open('{').Set("address",addresses[i]).Set("ok",done[i]!=0).Set("error",done[i] ? std::string() : errors[i]).Close('}');
    j.Close(']').Close('}');
    out.body=j.Text();
}

// Whether data starts as a picture of type does (PNG, JPEG, WebP).
bool PictureIs(const std::string& data, const std::string& type) {
    if(type=="image/png") return data.size()>8 && !data.compare(0,8,"\x89PNG\r\n\x1a\n",8);
    if(type=="image/jpeg") return data.size()>3 && !data.compare(0,3,"\xFF\xD8\xFF",3);
    if(type=="image/webp") return data.size()>12 && !data.compare(0,4,"RIFF") && !data.compare(8,4,"WEBP");
    return false;
}

// POST /api/party/asset {kind: logo or background, type, data (base64)}: a
// picture for the party's theme. A new logo takes the old one's place; a
// background photo goes after the others. index: where it is.
void PartyAsset(const web::Value& v, web::Reply& out) {
    Options o=Current();
    std::string folder=PartyFolder(o), kind, type, data, bytes;
    if(folder.empty()) { out.Error(400,"The settings aren't kept in a file (start NetDisc360 with --config), so pictures can't be kept."); return; }
    if(!Text(v,"kind",kind) || (kind!="logo" && kind!="background")) { out.Error(400,"kind is logo or background."); return; }
    const char* extension=NULL;
    Text(v,"type",type);
    for(size_t i=0;i<sizeof(PictureTypes)/sizeof(PictureTypes[0]);++i) if(type==PictureTypes[i][1]) extension=PictureTypes[i][0];
    if(!extension) { out.Error(400,"Send a PNG, JPEG or WebP picture."); return; }
    if(!Text(v,"data",data) || !backup::FromBase64(data,bytes) || bytes.empty()) { out.Error(400,"The picture didn't arrive whole; try again."); return; }
    if(bytes.size()>PartyPictureMost) {
        char size[32]; _snprintf_s(size,sizeof(size),_TRUNCATE,"%.1f",bytes.size()/1048576.0);
        out.Error(400,std::string("That picture is ")+size+" MB; "+Number(PartyPictureMost>>20)+" MB at most."); return;
    }
    if(!PictureIs(bytes,type)) { out.Error(400,std::string("That file isn't a ")+(extension[0]=='p' ? "PNG" : extension[0]=='j' ? "JPEG" : "WebP")+" picture."); return; }
    std::lock_guard<std::mutex> hold(PartyFilesLock);
    PartyPictures pictures=PicturesNow(o);
    if(kind=="background" && pictures.backgrounds.size()>=PartyBackgroundsMost) {
        out.Error(400,"A party has "+Number(PartyBackgroundsMost)+" background photos at most; remove one first."); return;
    }
    std::string file=kind=="logo" ? std::string("logo.")+extension : "background"+Number(pictures.most+1)+"."+extension;
    if(!config::MakeFolder(folder) || !config::WriteFile(InFolder(folder,file),bytes,false)) { out.Error(400,"The picture couldn't be saved in "+folder+"."); return; }
    if(kind=="logo" && !pictures.logo.empty() && pictures.logo!=file) config::RemoveFile(InFolder(folder,pictures.logo));
    Log("The LAN party's %s was added on the dashboard (%s).",kind=="logo" ? "logo" : "background photo",InFolder(folder,file).c_str());
    web::Json j;
    j.Open('{').Set("ok",true).Set("index",kind=="logo" ? 0 : int(pictures.backgrounds.size())).Close('}');
    out.body=j.Text();
}

// POST /api/party/asset/remove {kind, index?}: removes the logo, a background
// photo (by index), or every background photo (without one).
bool RemovePartyAsset(const web::Value& v, std::string& error) {
    Options o=Current();
    std::string kind;
    int index=-1;
    if(!Text(v,"kind",kind) || (kind!="logo" && kind!="background")) { error="kind is logo or background."; return false; }
    if(!Whole(v,"index",0,PartyBackgroundsMost-1,index,error) && !error.empty()) return false;
    std::lock_guard<std::mutex> hold(PartyFilesLock);
    PartyPictures pictures=PicturesNow(o);
    std::vector<std::string> gone;
    if(kind=="logo") { if(!pictures.logo.empty()) gone.push_back(pictures.logo); }
    else if(index<0) gone=pictures.backgrounds;
    else if(size_t(index)<pictures.backgrounds.size()) gone.push_back(pictures.backgrounds[size_t(index)]);
    else { error="There's no background photo "+Number(index+1)+"."; return false; }
    for(size_t i=0;i<gone.size();++i) config::RemoveFile(InFolder(PartyFolder(o),gone[i]));
    return true;
}

// GET /api/party/asset?kind=logo, or ?kind=background&n=0: the picture.
void PartyAssetFile(const web::Request& r, web::Reply& out) {
    Options o=Current();
    std::string kind=r.Param("kind"), n=r.Param("n"), file;
    PartyPictures pictures=PicturesNow(o);
    if(kind=="logo") file=pictures.logo;
    else if(kind=="background" && !n.empty() && n.size()<=3 && n.find_first_not_of("0123456789")==std::string::npos && size_t(atoi(n.c_str()))<pictures.backgrounds.size())
        file=pictures.backgrounds[size_t(atoi(n.c_str()))];
    if(file.empty() || !config::ReadFile(InFolder(PartyFolder(o),file),out.body,PartyPictureMost+1)) { out.Error(404,"There's no such picture."); return; }
    out.type=PictureType(file);
}

// GET /api/party/profiles/picture?gamertag=...&size=64 (or 32): the gamer
// picture a guest profile with that gamertag gets (picture.h).
void GuestPictureFile(const web::Request& r, web::Reply& out) {
    std::string tag=r.Param("gamertag");
    if(tag.empty() || tag.size()>GamertagLongest) { out.Error(400,"Which gamertag?"); return; }
    out.body=GamerPicturePng(tag,r.Param("size")=="32" ? 32 : 64);
    out.type="image/png";
}

// The LAN party's guest profiles (see guests.h) --------------------------------

// What the guest profile work is doing, for the page: one piece of work at a time.
struct ProfileWork {
    bool running;
    std::string what, step, result, error;
    long long at;  // When it started or ended (Unix seconds).
    ProfileWork() : running(false), at(0) {}
};
ProfileWork Work;  // Under GuestLock.
// The longest a file in a guest's content folder may be (a game's save can be
// big; a profile is a few MB).
const size_t ProfileFileMost = size_t(512)<<20;
const int ProfileTreeDeepest = 6;

std::string ProfilesFolder(const Options& o) { std::string b=BackupFolder(o); return b.empty() ? b : KitPath(b,"Profiles"); }

void WorkStep(const char* format, ...) {
    char text[512];
    va_list a; va_start(a,format); _vsnprintf_s(text,sizeof(text),_TRUNCATE,format,a); va_end(a);
    std::lock_guard<std::mutex> hold(GuestLock);
    Work.step=text;
}
// A record changed by the work: written back by name, then saved.
void KeepGuestProfile(const GuestProfile& p) {
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        GuestProfile* had=GuestProfileNamed(GuestProfiles,p.name);
        if(had) *had=p; else GuestProfiles.push_back(p);
    }
    Save();
}
void SetOn(GuestProfile& p, const std::string& console, bool on) {
    std::vector<std::string>::iterator at=std::find(p.on.begin(),p.on.end(),console);
    if(on && at==p.on.end()) p.on.push_back(console);
    if(!on && at!=p.on.end()) p.on.erase(at);
    std::vector<std::string>::iterator old=std::find(p.stale.begin(),p.stale.end(),console);
    if(!on && old!=p.stale.end()) p.stale.erase(old);
    if(!on && p.playedOn==console) { p.playedOn.clear(); p.stale.clear(); }
}
// p is on console now, as the record has it now (another console's copy
// may have been noted meanwhile); p gets the record.
// fresh: its copy there is as new as the one on the console they played
// on last (false: older, brought up to date later).
void MarkProfileOn(GuestProfile& p, const std::string& console, bool fresh = true) {
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        GuestProfile* had=GuestProfileNamed(GuestProfiles,p.name);
        if(had && had->xuid==p.xuid) p=*had;
    }
    SetOn(p,console,true);
    std::vector<std::string>::iterator old=std::find(p.stale.begin(),p.stale.end(),console);
    if(fresh && old!=p.stale.end()) p.stale.erase(old);
    if(!fresh && old==p.stale.end() && !p.playedOn.empty() && p.playedOn!=console) p.stale.push_back(console);
    KeepGuestProfile(p);
}
// Progress follows the player (Marcus): name signed in or plays on console
// with their guest profile (xuid), so the copy there is the newest and the
// others are older from now on; PushSeatsOnce brings those up to date.
void PlaysOn(const std::string& name, unsigned long long xuid, const std::string& console) {
    char hex[24];
    _snprintf_s(hex,sizeof(hex),_TRUNCATE,"%016llX",xuid);
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        GuestProfile* had=GuestProfileNamed(GuestProfiles,name);
        if(!had || had->xuid.empty() || _stricmp(had->xuid.c_str(),hex)) return;
        if(std::find(had->on.begin(),had->on.end(),console)==had->on.end()) had->on.push_back(console);
        std::vector<std::string> stale;
        for(size_t i=0;i<had->on.size();++i) if(had->on[i]!=console) stale.push_back(had->on[i]);
        if(had->playedOn==console && had->stale==stale) return;
        had->playedOn=console; had->stale=stale;
    }
    Save();
}
// The console with name's newest progress, when the copy on console is older
// than it ("" when it isn't).
std::string NewerOn(const std::string& name, const std::string& console) {
    std::lock_guard<std::mutex> hold(GuestLock);
    GuestProfile* had=GuestProfileNamed(GuestProfiles,name);
    if(!had || had->playedOn.empty() || had->playedOn==console) return std::string();
    if(std::find(had->stale.begin(),had->stale.end(),console)==had->stale.end()) return std::string();
    if(std::find(had->on.begin(),had->on.end(),had->playedOn)==had->on.end()) return std::string();
    return had->playedOn;
}
// A guest who signs in (or joins) on a console's party screen with an
// offline profile of their own, one made there by hand: it becomes their
// guest profile, unless NetDisc360's for them is on a console already, and
// goes to the party's other consoles like the others (PushSeatProfilesSoon).
void AdoptGuestProfile(const std::string& name, unsigned long long xuid, const std::string& gamertag, const std::string& console) {
    char hex[24];
    _snprintf_s(hex,sizeof(hex),_TRUNCATE,"%016llX",xuid);
    std::string id;
    if(name.empty() || !OfflineXuid(hex,id)) return;
    GuestProfile p;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        GuestProfile* had=GuestProfileNamed(GuestProfiles,name);
        if(had && had->xuid==id) {
            if(std::find(had->on.begin(),had->on.end(),console)!=had->on.end()) return;
            p=*had;
        } else if(had && !had->xuid.empty() && !had->on.empty()) return;  // Theirs from NetDisc360, on a console.
        else {
            if(had) p=*had; else p.name=name;
            // No other guest's profile is this one.
            for(size_t i=0;i<GuestProfiles.size();++i) if(GuestProfiles[i].xuid==id && !SameName(GuestProfiles[i].name,name)) return;
            p.xuid=id; p.gamertag=gamertag.empty() ? id : gamertag; p.made=(long long)time(NULL); p.madeOn=console; p.adopted=true; p.on.clear();
        }
    }
    SetOn(p,console,true);
    KeepGuestProfile(p);
    Log("%s: %s's own profile %s (%s) is their guest profile now, for every party console.",console.c_str(),name.c_str(),p.gamertag.c_str(),id.c_str());
    PushSeatProfilesSoon();
}

// Every file under folder on the console, by its path under it (with /).
bool ReadTree(FtpClient& ftp, const std::string& folder, const std::string& under, std::map<std::string,std::string>& files, std::string& error, int depth = 0) {
    std::vector<FtpEntry> entries;
    std::string here=under.empty() ? folder : folder+"/"+under;
    if(!ftp.List(here.c_str(),entries)) { error="Couldn't open "+DashPath(here)+": "+ftp.Error(); return false; }
    for(size_t i=0;i<entries.size();++i) {
        const FtpEntry& e=entries[i];
        if(e.name.empty() || e.name=="." || e.name=="..") continue;
        std::string path=under.empty() ? e.name : under+"/"+e.name;
        if(e.folder) {
            if(depth>=ProfileTreeDeepest) { error=DashPath(folder+"/"+path)+" goes deeper than a content folder does."; return false; }
            if(!ReadTree(ftp,folder,path,files,error,depth+1)) return false;
            continue;
        }
        std::vector<unsigned char> data;
        if(!ftp.Retrieve((folder+"/"+path).c_str(),data,ProfileFileMost)) { error="Couldn't read "+DashPath(folder+"/"+path)+": "+ftp.Error(); return false; }
        files[path].assign(data.begin(),data.end());
    }
    return true;
}
// Writes files (paths under folder, with /) to the console, making their folders.
bool WriteTree(FtpClient& ftp, const std::string& folder, const std::map<std::string,std::string>& files, std::string& error) {
    std::set<std::string> made;
    for(std::map<std::string,std::string>::const_iterator f=files.begin();f!=files.end();++f) {
        std::string path=folder+"/"+f->first;
        for(size_t cut=std::string("/Hdd1").size();(cut=path.find('/',cut+1))!=std::string::npos;) {
            std::string parent=path.substr(0,cut);
            if(made.insert(parent).second) EnsureFolder(ftp,parent);
        }
        if(!StoreChecked(ftp,path,f->second)) { error="Couldn't write "+DashPath(path)+": "+ftp.Error(); return false; }
    }
    return true;
}
// Removes folder and everything in it from the console.
bool DeleteTree(FtpClient& ftp, const std::string& folder, std::string& error, int depth = 0) {
    std::vector<FtpEntry> entries;
    if(!ftp.List(folder.c_str(),entries)) { error="Couldn't open "+DashPath(folder)+": "+ftp.Error(); return false; }
    for(size_t i=0;i<entries.size();++i) {
        const FtpEntry& e=entries[i];
        if(e.name.empty() || e.name=="." || e.name=="..") continue;
        std::string path=folder+"/"+e.name;
        if(e.folder ? depth<ProfileTreeDeepest && DeleteTree(ftp,path,error,depth+1) : ftp.Delete(path.c_str())) continue;
        if(!e.folder || error.empty()) error="Couldn't delete "+DashPath(path)+": "+ftp.Error();
        return false;
    }
    if(!ftp.RemoveFolder(folder.c_str())) { error="Couldn't delete "+DashPath(folder)+": "+ftp.Error(); return false; }
    return true;
}

// Whether the profile xuid is signed in on the console, as its Aurora says
// (1 yes, 0 no, -1 it can't tell).
int SignedIn(const Console& c, const Options& o, const std::string& xuid) {
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,5);
    std::string body;
    web::Value v;
    if(!aurora.Get("/profile","/getProfileInfo",body) || !web::Parse(body,v) || v.type!=web::Value::Array) return -1;
    for(size_t i=0;i<v.items.size();++i) {
        const web::Value* x=v.items[i].Get("xuid");
        if(x && x->type==web::Value::String && !_stricmp(x->text.c_str(),xuid.c_str())) {
            const web::Value* in=v.items[i].Get("signedin");
            return in && in->type==web::Value::Number && in->number==0 ? 0 : 1;
        }
    }
    return 0;
}

// The consoles guest profiles go on: the party's, or every console NetDisc360 knows.
std::vector<Console*> ProfileConsoles() {
    Party party=CurrentParty();
    std::vector<std::string> addresses=party.consoles;
    if(addresses.empty()) {
        std::lock_guard<std::mutex> hold(SettingsLock);
        for(size_t i=0;i<Known.size();++i) addresses.push_back(Known[i].address);
    }
    std::vector<Console*> out;
    for(size_t i=0;i<addresses.size();++i) {
        Console* c=ConsoleIfKnown(inet_addr(addresses[i].c_str()));
        if(c && std::find(out.begin(),out.end(),c)==out.end()) out.push_back(c);
    }
    return out;
}
std::string ConsoleWord(const Console& c) { std::string name=NameOf(c); return name.empty() ? std::string(c.text) : name; }
// The consoles at these addresses that NetDisc360 knows.
std::vector<Console*> ConsolesAt(const std::vector<std::string>& addresses) {
    std::vector<Console*> out;
    for(size_t i=0;i<addresses.size();++i) {
        Console* c=ConsoleIfKnown(inet_addr(addresses[i].c_str()));
        if(c && std::find(out.begin(),out.end(),c)==out.end()) out.push_back(c);
    }
    return out;
}
// profiles.ini in NetDisc360's folder on the console (users.h): the profiles
// the records say are on it, and whose they are, so another NetDisc360 that
// meets the console knows them. The lines of profiles this computer has no
// record of (another computer's) stay. False if it couldn't be written.
bool WriteProfileMarks(FtpClient& ftp, const Console& c, const Options& o) {
    std::vector<ProfileMark> marks, had;
    std::vector<unsigned char> data;
    if(ftp.Retrieve((XboxAppFolder(o)+"/profiles.ini").c_str(),data,1<<20)) ReadProfileMarks(std::string(data.begin(),data.end()),had);
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        for(size_t i=0;i<had.size();++i) {
            bool ours=false;
            for(size_t k=0;k<GuestProfiles.size() && !ours;++k) ours=GuestProfiles[k].xuid==had[i].xuid;
            if(!ours) marks.push_back(had[i]);
        }
        for(size_t i=0;i<GuestProfiles.size();++i) {
            const GuestProfile& p=GuestProfiles[i];
            if(p.xuid.empty() || std::find(p.on.begin(),p.on.end(),std::string(c.text))==p.on.end()) continue;
            ProfileMark m;
            m.xuid=p.xuid; m.name=p.name; m.gamertag=p.gamertag; m.made=p.made; m.adopted=p.adopted;
            User* u=UserNamed(Users,p.name);
            if(u) m.user=u->id;
            marks.push_back(m);
        }
    }
    std::map<std::string,std::string> files;
    files["profiles.ini"]=ProfileMarksText(marks);
    std::string error;
    if(WriteTree(ftp,XboxAppFolder(o),files,error)) return true;
    Log("%s: couldn't write the list of NetDisc360's profiles there: %s",ConsoleWord(c).c_str(),error.c_str());
    return false;
}
void MarkProfilesOn(const std::vector<Console*>& consoles, const Options& o) {
    for(size_t k=0;k<consoles.size();++k) {
        Busy busy(consoles[k]);
        FtpClient ftp(consoles[k]->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        if(ftp.Open()) WriteProfileMarks(ftp,*consoles[k],o);
    }
}

// The NetDisc360.xex plugin's way (plugin/profiles_job.h): the job on the
// hard drive's root, which the plugin takes within seconds and does while
// Aurora stays on screen. 1: made (done says how each went); 0: no plugin
// took it (or it couldn't make any), so the helper does it; -1: taken, but
// no answer came (error says so: the helper isn't started then, as the
// plugin may still be making them). A console whose plugin didn't take a job
// isn't asked again while the server runs.
const char PluginJobPath[]="/Hdd1/NetDisc360.job", PluginDonePath[]="/Hdd1/NetDisc360.done";
const double PluginTakeSeconds=6;
std::mutex PluginJobLock;
std::set<std::string> NoPluginJobs;  // Under PluginJobLock.
int PluginProfileJob(Console& c, const Options& o, const std::string& folder, const std::string& job, const std::vector<std::string>& gamertags, ProfileJobDone& done, std::string& error) {
    if(folder.compare(0,6,"/Hdd1/")) return 0;
    { std::lock_guard<std::mutex> hold(PluginJobLock); if(NoPluginJobs.count(c.text)) return 0; }
    std::string under=folder.substr(5);
    for(size_t i=0;i<under.size();++i) if(under[i]=='/') under[i]='\\';
    auto clean=[&](FtpClient& ftp) {
        for(size_t i=0;i<gamertags.size();++i)
            for(int size=64;size>=32;size-=32) ftp.Delete((folder+"/"+ProfilePictureFile(int(i)+1,size)).c_str());
    };
    {
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
        ftp.Delete(PluginDonePath);
        if(!ftp.Open() || !StoreChecked(ftp,PluginJobPath,ProfileJobText(job,gamertags,true,"folder="+under+"\r\n"))) return 0;
    }
    // Taken: the plugin deletes it first.
    bool taken=false;
    for(double until=Now()+PluginTakeSeconds;!taken && Now()<until;) {
        Sleep(1000);
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        taken=ftp.Open() && !FtpHas(ftp,"/Hdd1","NetDisc360.job") && ftp.Code()/100==2;
    }
    if(!taken) {
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        // Gone after all (taken just now): wait for it below.
        if(ftp.Open() && ftp.Delete(PluginJobPath)) {
            { std::lock_guard<std::mutex> hold(PluginJobLock); NoPluginJobs.insert(c.text); }
            XboxLog(c,"its NetDisc360.xex plugin doesn't make guest profiles (an older one, or none), so the helper does.");
            return 0;
        }
    }
    XboxLog(c,"making %s with its NetDisc360.xex plugin (Aurora stays on screen).",Count(int(gamertags.size()),"guest profile","guest profiles").c_str());
    std::string text;
    for(double until=Now()+20+10*double(gamertags.size());;Sleep(1000)) {
        if(Now()>until) { error="The console's NetDisc360.xex plugin took the job but didn't answer: look at its netiso.log."; return -1; }
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        std::vector<unsigned char> data;
        if(!ftp.Open() || !ftp.Retrieve(PluginDonePath,data,64*1024)) continue;
        text.assign(data.begin(),data.end());
        ftp.Delete(PluginDonePath);
        clean(ftp);
        break;
    }
    if(!ReadProfileDone(text,done) || done.job!=job) { error="The plugin's answer isn't this job's."; return -1; }
    if(done.xuids.empty()) {
        // It couldn't make any (xam may not take it from a plugin): the helper's way, from now on.
        { std::lock_guard<std::mutex> hold(PluginJobLock); NoPluginJobs.insert(c.text); }
        XboxLog(c,"its plugin couldn't make the guest profiles (%s), so the helper does.",done.errors.empty() ? "no reason given" : done.errors.begin()->second.c_str());
        done=ProfileJobDone();
        return 0;
    }
    return 1;
}

// Profiles made by NetDiscParty.xex (party/main.cpp, MakeJob), on a
// console that shows it, when every console does (none can start the helper
// from Aurora): the app sees "makeprofiles <job>" in the party, asks for the
// job and its gamer pictures (PartyJobAsk) and answers with what the helper
// writes (ProfileDone). One job at a time.
struct PartyAppJob { std::string console, job, text, done; std::map<std::string,std::string> pictures; bool answered; PartyAppJob() : answered(false) {} };
std::mutex PartyAppJobLock;
PartyAppJob AppJob;  // Under PartyAppJobLock; console "" when there is none.
std::string PartyAppJobFor(const std::string& console) {
    std::lock_guard<std::mutex> hold(PartyAppJobLock);
    return AppJob.console==console && !AppJob.answered ? AppJob.job : std::string();
}
std::string PartyAppJobAnswer(const std::string& console, int index, const std::string& body) {
    std::lock_guard<std::mutex> hold(PartyAppJobLock);
    if(AppJob.console!=console || AppJob.answered) return std::string();
    if(index==0) return AppJob.text;
    if(index==1) { std::map<std::string,std::string>::const_iterator p=AppJob.pictures.find(body); return p==AppJob.pictures.end() ? std::string() : p->second; }
    if(index==2) { AppJob.done=body; AppJob.answered=true; return "ok\n"; }
    return std::string();
}
bool PartyAppProfileJob(Console& c, const std::vector<std::string>& gamertags, ProfileJobDone& done, std::string& error) {
    std::string job=Number((long long)time(NULL));
    {
        std::lock_guard<std::mutex> hold(PartyAppJobLock);
        AppJob=PartyAppJob();
        AppJob.console=c.text; AppJob.job=job; AppJob.text=ProfileJobText(job,gamertags,true);
        for(size_t i=0;i<gamertags.size();++i)
            for(int size=64;size>=32;size-=32) AppJob.pictures[ProfilePictureFile(int(i)+1,size)]=GamerPicturePng(gamertags[i],size);
    }
    PartyNews();
    XboxLog(c,"making %s with the LAN party app (every console shows it).",Count(int(gamertags.size()),"guest profile","guest profiles").c_str());
    std::string text;
    for(double until=Now()+30+10*double(gamertags.size());;Sleep(500)) {
        {
            std::lock_guard<std::mutex> hold(PartyAppJobLock);
            if(AppJob.answered) { text=AppJob.done; AppJob=PartyAppJob(); break; }
            if(Now()>until) { AppJob=PartyAppJob(); error="The LAN party app didn't answer (an older one can't make profiles: it updates itself back in Aurora)."; break; }
        }
    }
    PartyNews();
    if(!error.empty()) return false;
    if(!ReadProfileDone(text,done) || done.job!=job) { error="The LAN party app's answer isn't this job's."; return false; }
    return true;
}

// Makes gamertags as profiles on console c with the helper's profile job
// (ProfileJob in shared/helper.h): the job in the helper's folder, the helper
// started from Aurora, its answer read once Aurora is back. False, with why
// in error, if the job didn't run; done says how each profile went.
bool RunProfileJob(Console& c, const Options& o, const std::vector<std::string>& gamertags, ProfileJobDone& done, std::string& error) {
    std::string folder=XboxAppFolder(o), device=DevicePath(folder), job=Number((long long)time(NULL));
    if(device.empty()) { error="The helper is started from the hard drive only, and NetDisc360's folder is in "+folder+"."; return false; }
    std::string why;
    if(!SafeSoon(c,StartWaitMost,why)) { error="Not now: "+why+"."; return false; }
    {
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
        if(!ftp.Open()) { error=std::string("Aurora's FTP server doesn't answer (it does while Aurora is on screen): ")+ftp.Error(); return false; }
        if(!FtpHas(ftp,folder,HelperXex)) { error="NetDisc360's helper isn't on it yet ("+DashPath(folder+"/"+HelperXex)+"): it's written while the console is in Aurora."; return false; }
        ftp.Delete((folder+"/"+ProfileDone).c_str());
        // Each guest's gamer picture (picture.h) beside the job.
        for(size_t i=0;i<gamertags.size();++i)
            for(int size=64;size>=32;size-=32)
                if(!StoreChecked(ftp,folder+"/"+ProfilePictureFile(int(i)+1,size),GamerPicturePng(gamertags[i],size))) { error=std::string("Couldn't write the gamer pictures: ")+ftp.Error(); return false; }
        ftp.Close();
    }
    // The NetDisc360.xex plugin makes them under Aurora if it can (no Aurora restart).
    int plugin=PluginProfileJob(c,o,folder,job,gamertags,done,error);
    if(plugin>0) return true;
    if(plugin<0) return false;
    {
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
        if(!ftp.Open() || !StoreChecked(ftp,folder+"/"+ProfileJob,ProfileJobText(job,gamertags,true))) { error=std::string("Couldn't write the job: ")+ftp.Error(); return false; }
        ftp.Close();
    }
    AuroraWeb aurora(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,8);
    if(!aurora.Launch(device,HelperXex)) { error="Aurora didn't start the helper: "+aurora.Error()+"."; return false; }
    XboxLog(c,"making %s with the helper (started from Aurora).",Count(int(gamertags.size()),"guest profile","guest profiles").c_str());
    // Aurora goes while the helper works (a few seconds a profile), then comes back.
    Sleep(4000);
    std::string text;
    for(double until=Now()+40+10*double(gamertags.size());;Sleep(2000)) {
        if(Now()>until) { error="Aurora didn't come back with the helper's answer: look at the console, and at "+DashPath(folder)+"\\netiso.log."; return false; }
        AuroraWeb back(c.address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
        if(!back.InAurora()) continue;
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        std::vector<unsigned char> data;
        if(!ftp.Open() || !ftp.Retrieve((folder+"/"+ProfileDone).c_str(),data,64*1024)) {
            if(ftp.Missing() && FtpHas(ftp,folder,ProfileJob)) { error="The helper didn't start: the job is still there."; return false; }
            continue;
        }
        text.assign(data.begin(),data.end());
        ftp.Delete((folder+"/"+ProfileDone).c_str());
        for(size_t i=0;i<gamertags.size();++i)
            for(int size=64;size>=32;size-=32) ftp.Delete((folder+"/"+ProfilePictureFile(int(i)+1,size)).c_str());
        break;
    }
    if(!ReadProfileDone(text,done) || done.job!=job) { error="The helper's answer isn't this job's."; return false; }
    return true;
}

// Keeps a copy of a guest's content folder from console c on this computer
// (Backups/Profiles/<XUID>: the zip and its .ini). False, with why in error.
bool KeepProfileCopy(const GuestProfile& p, const Console& c, const Options& o, const std::map<std::string,std::string>& files, ProfileCopy& copy, std::string& error) {
    std::string root=ProfilesFolder(o);
    if(root.empty()) { error="There's no settings folder to keep it in."; return false; }
    std::string folder=KitPath(root,p.xuid);
    config::MakeFolder(BackupFolder(o)); config::MakeFolder(root); config::MakeFolder(folder);
    std::map<std::string,std::string> zipped;
    long long size=0;
    for(std::map<std::string,std::string>::const_iterator f=files.begin();f!=files.end();++f) { zipped["Content/"+p.xuid+"/"+f->first]=f->second; size+=(long long)f->second.size(); }
    copy=ProfileCopy();
    copy.time=(long long)time(NULL);
    copy.file=ProfileCopyName(copy.time,c.text);
    copy.name=p.name; copy.gamertag=p.gamertag; copy.xuid=p.xuid; copy.console=c.text; copy.size=size; copy.user=UserIdOf(p.name);
    std::map<std::string,std::string>::const_iterator package=files.find("FFFE07D1/00010000/"+p.xuid);
    ProfileStats stats;
    if(package!=files.end() && ReadProfileStats(package->second,stats)) { copy.gamerscore=stats.gamerscore; copy.achievements=stats.achievements; }
    std::string zip=backup::Zip(zipped,copy.time), back;
    if(!config::WriteFile(KitPath(folder,copy.file),zip,false) || !config::ReadFile(KitPath(folder,copy.file),back,zip.size()+1) || back!=zip) {
        error="Couldn't write "+config::FromUtf8(KitPath(folder,copy.file));
        return false;
    }
    std::string ini=copy.file.substr(0,copy.file.size()-4)+".ini";
    if(!config::WriteFile(KitPath(folder,ini),ProfileCopyIni(copy),false)) { error="Couldn't write "+config::FromUtf8(KitPath(folder,ini)); return false; }
    return true;
}
// The files of a kept copy, by their path under the content folder.
bool OpenProfileCopy(const Options& o, const ProfileCopy& copy, std::map<std::string,std::string>& files, std::string& error) {
    std::string data;
    std::map<std::string,std::string> zipped;
    std::string path=KitPath(KitPath(ProfilesFolder(o),copy.xuid),copy.file);
    if(!config::ReadFile(path,data,size_t(2048)<<20) || !backup::UnzipPaths(data,zipped,error)) { if(error.empty()) error="Couldn't read "+config::FromUtf8(path); return false; }
    files.clear();
    std::string prefix="Content/"+copy.xuid+"/";
    for(std::map<std::string,std::string>::const_iterator f=zipped.begin();f!=zipped.end();++f)
        if(!f->first.compare(0,prefix.size(),prefix) && f->first.size()>prefix.size() && f->first.find("..")==std::string::npos) files[f->first.substr(prefix.size())]=f->second;
    if(!files.count("FFFE07D1/00010000/"+copy.xuid)) { error=copy.file+" has no profile in it."; return false; }
    return true;
}

// Makes, puts back or copies the guests' profiles so each of the guests
// named has one on every console (ProfileConsoles, or only those at these
// addresses: the Users page's "Put on"): a kept copy goes back if there is
// one, else one console makes it; then it's copied to the others. Runs on
// its own thread; Work tells the page how it goes.
void MakeGuestProfilesOn(std::vector<std::string> names, std::vector<std::string> only) {
    Options o=Current();
    std::vector<Console*> consoles=only.empty() ? ProfileConsoles() : ConsolesAt(only);
    std::vector<std::string> notes, failed;
    if(consoles.empty()) failed.push_back("No console has used NetDisc360 yet.");
    // Who needs what: the record for each name (made if it's new).
    std::vector<GuestProfile> todo;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        for(size_t i=0;i<names.size();++i) {
            GuestProfile* p=GuestProfileNamed(GuestProfiles,names[i]);
            if(!p) {
                std::vector<std::string> taken;
                for(size_t k=0;k<GuestProfiles.size();++k) taken.push_back(GuestProfiles[k].gamertag);
                GuestProfile fresh;
                fresh.name=names[i];
                fresh.gamertag=GuestGamertag(names[i],taken);
                GuestProfiles.push_back(fresh);
                p=&GuestProfiles.back();
            }
            todo.push_back(*p);
        }
    }
    Save();
    // Which consoles have each one now (its content folder), and which can be reached.
    std::vector<Console*> open;
    for(size_t k=0;k<consoles.size() && failed.empty();++k) {
        Console& c=*consoles[k];
        WorkStep("Looking at %s",ConsoleWord(c).c_str());
        Busy busy(&c);
        FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),10);
        if(!ftp.Open()) { notes.push_back(ConsoleWord(c)+" isn't in Aurora, so its profiles come later"); continue; }
        open.push_back(&c);
        for(size_t i=0;i<todo.size();++i)
            if(!todo[i].xuid.empty()) SetOn(todo[i],c.text,ftp.Enters(ContentFolderFtp(todo[i].xuid).c_str()));
        ftp.Close();
    }
    if(failed.empty() && open.empty()) failed.push_back("None of the consoles is in Aurora (its FTP server answers only then).");
    // Those that are on no console: their best kept copy, or a new one.
    std::vector<size_t> make;
    std::map<size_t,std::map<std::string,std::string> > sources;
    for(size_t i=0;i<todo.size() && failed.empty();++i) {
        GuestProfile& p=todo[i];
        if(!p.xuid.empty() && !p.on.empty()) continue;
        std::vector<ProfileCopy> copies=p.xuid.empty() ? std::vector<ProfileCopy>() : ProfileCopies(KitPath(ProfilesFolder(o),p.xuid));
        const ProfileCopy* best=BestProfileCopy(copies);
        std::string error;
        if(best && OpenProfileCopy(o,*best,sources[i],error)) {
            notes.push_back(p.name+" gets their profile back (from "+best->console+(best->gamerscore>=0 ? ", "+Number(best->gamerscore)+" G" : std::string())+")");
            continue;
        }
        if(best) notes.push_back(p.name+"'s kept profile couldn't be read ("+error+"), so they get a new one");
        sources.erase(i);
        p.xuid.clear(); p.on.clear();
        make.push_back(i);
    }
    // One console makes the new ones: the Gamemaster's if it's in Aurora.
    if(!make.empty() && failed.empty()) {
        Party party=CurrentParty();
        // Not one showing the party wheel: the helper starts from Aurora.
        Console* maker=NULL;
        for(size_t k=0;k<open.size();++k) if(!ShowsWheel(open[k]->text) && (!maker || open[k]->text==party.gamemaster)) maker=open[k];
        // Every one shows the party app: it makes them (the Gamemaster's first).
        bool app=false;
        if(!maker) for(size_t k=0;k<open.size();++k) if(ShowsWheel(open[k]->text) && (!maker || open[k]->text==party.gamemaster)) { maker=open[k]; app=true; }
        if(!maker) failed.push_back("No console can make the new profiles now: one in Aurora or showing the LAN party app can");
        for(size_t from=0;maker && from<make.size();from+=ProfileJobMost) {
            std::vector<std::string> tags;
            for(size_t n=from;n<make.size() && n<from+ProfileJobMost;++n) tags.push_back(todo[make[n]].gamertag);
            WorkStep(app ? "%s makes %s in the LAN party app" : "%s makes %s (Aurora is back in a moment)",ConsoleWord(*maker).c_str(),Count(int(tags.size()),"profile","profiles").c_str());
            ProfileJobDone done;
            std::string error;
            if(!(app ? PartyAppProfileJob(*maker,tags,done,error) : RunProfileJob(*maker,o,tags,done,error))) { failed.push_back(ConsoleWord(*maker)+" couldn't make them: "+error); break; }
            for(size_t n=from;n<make.size() && n<from+ProfileJobMost;++n) {
                GuestProfile& p=todo[make[n]];
                int slot=int(n-from)+1;
                if(!done.xuids.count(slot)) { failed.push_back(p.name+": "+(done.errors.count(slot) ? done.errors[slot] : std::string("the helper said nothing about it."))); continue; }
                p.xuid=done.xuids[slot]; p.made=(long long)time(NULL); p.madeOn=maker->text; p.on.assign(1,maker->text);
                XboxLog(*maker,"made the guest profile %s (%s) for %s.",p.gamertag.c_str(),p.xuid.c_str(),p.name.c_str());
                // Without its picture it's a profile all the same.
                if(done.pictureErrors.count(slot)) XboxLog(*maker,"couldn't give %s its gamer picture: %s",p.gamertag.c_str(),done.pictureErrors[slot].c_str());
                KeepGuestProfile(p);
            }
        }
    }
    // Then each goes on the consoles that don't have it.
    for(size_t i=0;i<todo.size() && failed.empty();++i) {
        GuestProfile& p=todo[i];
        if(p.xuid.empty()) continue;
        std::map<std::string,std::string>& files=sources[i];
        for(size_t k=0;k<open.size();++k) {
            Console& c=*open[k];
            if(std::find(p.on.begin(),p.on.end(),std::string(c.text))!=p.on.end()) continue;
            std::string error;
            if(files.empty()) {
                // Read from a console that has it, the one that made it first;
                // those looked at just now first, then the others it's on
                // (the Users page puts it on one console from another).
                std::vector<Console*> from, more=ConsolesAt(p.on);
                for(size_t s=0;s<open.size();++s) if(std::find(p.on.begin(),p.on.end(),std::string(open[s]->text))!=p.on.end()) from.insert(open[s]->text==p.madeOn ? from.begin() : from.end(),open[s]);
                for(size_t s=0;s<more.size();++s) if(std::find(open.begin(),open.end(),more[s])==open.end()) from.push_back(more[s]);
                if(from.empty()) { notes.push_back(p.name+" is on no console in Aurora now, so it's copied later"); break; }
                std::string tried;
                for(size_t s=0;s<from.size() && files.empty();++s) {
                    WorkStep("Reading %s's profile from %s",p.name.c_str(),ConsoleWord(*from[s]).c_str());
                    Busy busy(from[s]);
                    FtpClient ftp(from[s]->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
                    error.clear();
                    if(ftp.Open() && ReadTree(ftp,ContentFolderFtp(p.xuid),std::string(),files,error)) break;
                    tried+=(tried.empty() ? "" : "; ")+ConsoleWord(*from[s])+": "+(error.empty() ? std::string(ftp.Error()) : error);
                    files.clear();
                }
                if(files.empty()) { failed.push_back("Couldn't read "+p.name+"'s profile on "+tried); break; }
            }
            WorkStep("Copying %s's profile to %s",p.name.c_str(),ConsoleWord(c).c_str());
            Busy busy(&c);
            FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
            if(!ftp.Open() || !WriteTree(ftp,ContentFolderFtp(p.xuid),files,error)) {
                failed.push_back("Couldn't copy "+p.name+"'s profile to "+ConsoleWord(c)+": "+(error.empty() ? std::string(ftp.Error()) : error));
                continue;
            }
            SetOn(p,c.text,true);
            XboxLog(c,"has the guest profile %s (%s) for %s now.",p.gamertag.c_str(),p.xuid.c_str(),p.name.c_str());
        }
        if(!p.made) p.made=(long long)time(NULL);
        KeepGuestProfile(p);
    }
    MarkProfilesOn(open,o);
    int ready=0;
    for(size_t i=0;i<todo.size();++i) if(!todo[i].xuid.empty() && todo[i].on.size()>=open.size() && !open.empty()) ++ready;
    std::string result=Count(ready,"guest has a profile","guests have a profile")+" on "+(open.size()==consoles.size() ? "every console" : Count(int(open.size()),"console","consoles"));
    for(size_t i=0;i<notes.size();++i) result+=". "+notes[i];
    Log("Guest profiles: %s.%s%s",result.c_str(),failed.empty() ? "" : " ",failed.empty() ? "" : failed[0].c_str());
    std::lock_guard<std::mutex> hold(GuestLock);
    Work.running=false; Work.step.clear(); Work.at=(long long)time(NULL);
    Work.result=result+".";
    Work.error.clear();
    for(size_t i=0;i<failed.size();++i) Work.error+=(i ? " " : "")+failed[i]+(failed[i].empty() || failed[i][failed[i].size()-1]=='.' ? "" : ".");
}

void MakeGuestProfiles(std::vector<std::string> names) { MakeGuestProfilesOn(names,std::vector<std::string>()); }

// Keeps a copy of each named guest's content folder from every console that
// has it, then removes it there: never one the server didn't make (its
// package must have the record's gamertag), nor one signed in now.
void RemoveGuestProfilesFrom(std::vector<std::string> names, std::vector<std::string> only) {
    Options o=Current();
    std::vector<Console*> consoles=only.empty() ? ProfileConsoles() : ConsolesAt(only), touched;
    std::vector<std::string> failed, notes;
    int removed=0, kept=0;
    for(size_t i=0;i<names.size();++i) {
        GuestProfile p;
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            GuestProfile* had=GuestProfileNamed(GuestProfiles,names[i]);
            if(!had || had->xuid.empty()) continue;
            p=*had;
        }
        // Its consoles: the party's, and any other it was put on (or only those asked for).
        std::vector<Console*> where=consoles;
        for(size_t k=0;k<p.on.size() && only.empty();++k) {
            Console* c=ConsoleIfKnown(inet_addr(p.on[k].c_str()));
            if(c && std::find(where.begin(),where.end(),c)==where.end()) where.push_back(c);
        }
        for(size_t k=0;k<where.size();++k) {
            Console& c=*where[k];
            WorkStep("Keeping %s's profile from %s",p.name.c_str(),ConsoleWord(c).c_str());
            Busy busy(&c);
            FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
            if(!ftp.Open()) {
                if(std::find(p.on.begin(),p.on.end(),std::string(c.text))!=p.on.end()) notes.push_back(ConsoleWord(c)+" isn't in Aurora, so "+p.name+"'s profile stays there for now");
                continue;
            }
            std::string folder=ContentFolderFtp(p.xuid), error;
            if(!ftp.Enters(folder.c_str())) { SetOn(p,c.text,false); continue; }
            if(p.adopted && p.madeOn==c.text) { notes.push_back(p.name+"'s own profile stays on "+ConsoleWord(c)+", where they made it"); continue; }
            std::map<std::string,std::string> files;
            if(!ReadTree(ftp,folder,std::string(),files,error)) { failed.push_back(p.name+" on "+ConsoleWord(c)+": "+error); continue; }
            std::map<std::string,std::string>::const_iterator package=files.find("FFFE07D1/00010000/"+p.xuid);
            ProfileStats stats;
            // The package's name is its gamertag, or (as xam names one it
            // makes, seen on the consoles 2026-11-01) its own XUID.
            if(package==files.end() || !ReadProfileStats(package->second,stats) || (_stricmp(stats.gamertag.c_str(),p.gamertag.c_str()) && _stricmp(stats.gamertag.c_str(),p.xuid.c_str()))) {
                failed.push_back(p.name+" on "+ConsoleWord(c)+": "+DashPath(folder)+" isn't the profile NetDisc360 made ("+(package==files.end() ? std::string("no profile in it") : "it's called "+stats.gamertag)+"), so it's left alone");
                continue;
            }
            if(SignedIn(c,o,p.xuid)==1) { failed.push_back(p.name+" is signed in on "+ConsoleWord(c)+": sign them out first"); continue; }
            ProfileCopy copy;
            if(!KeepProfileCopy(p,c,o,files,copy,error)) { failed.push_back(p.name+" on "+ConsoleWord(c)+": "+error+", so it's not removed"); continue; }
            ++kept;
            WorkStep("Removing %s's profile from %s",p.name.c_str(),ConsoleWord(c).c_str());
            if(!DeleteTree(ftp,folder,error)) { failed.push_back(p.name+" on "+ConsoleWord(c)+": "+error+" (a copy is kept)"); continue; }
            ++removed;
            SetOn(p,c.text,false);
            if(std::find(touched.begin(),touched.end(),&c)==touched.end()) touched.push_back(&c);
            XboxLog(c,"guest profile %s (%s) for %s kept as %s and removed.",p.gamertag.c_str(),p.xuid.c_str(),p.name.c_str(),copy.file.c_str());
        }
        KeepGuestProfile(p);
    }
    MarkProfilesOn(touched,o);
    std::string result=Count(removed,"guest profile removed","guest profiles removed")+", "+Count(kept,"copy","copies")+" kept in "+config::FromUtf8(ProfilesFolder(o));
    for(size_t i=0;i<notes.size();++i) result+=". "+notes[i];
    Log("Guest profiles: %s.",result.c_str());
    if(removed) Event(EventInfo,"%s",Count(removed,"guest profile removed from the consoles","guest profiles removed from the consoles").c_str());
    std::lock_guard<std::mutex> hold(GuestLock);
    Work.running=false; Work.step.clear(); Work.at=(long long)time(NULL);
    Work.result=result+".";
    Work.error.clear();
    for(size_t i=0;i<failed.size();++i) Work.error+=(i ? " " : "")+failed[i]+".";
}

void RemoveGuestProfiles(std::vector<std::string> names) { RemoveGuestProfilesFrom(names,std::vector<std::string>()); }

// Keeps a copy of each named user's content folder (their profile and
// saves) from each console that has it, or only those at these addresses,
// and leaves it there (the Users page's "Back up").
void BackUpGuestProfiles(std::vector<std::string> names, std::vector<std::string> only) {
    Options o=Current();
    std::vector<std::string> failed, notes;
    std::vector<Console*> touched;
    int kept=0;
    for(size_t i=0;i<names.size();++i) {
        GuestProfile p;
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            GuestProfile* had=GuestProfileNamed(GuestProfiles,names[i]);
            if(!had || had->xuid.empty()) continue;
            p=*had;
        }
        std::vector<Console*> where=ConsolesAt(only.empty() ? p.on : only);
        if(where.empty()) { notes.push_back(p.name+"'s profile is on no console NetDisc360 knows now"); continue; }
        for(size_t k=0;k<where.size();++k) {
            Console& c=*where[k];
            WorkStep("Backing up %s's profile from %s",p.name.c_str(),ConsoleWord(c).c_str());
            Busy busy(&c);
            FtpClient ftp(c.address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
            if(!ftp.Open()) { notes.push_back(ConsoleWord(c)+" isn't in Aurora, so "+p.name+"'s profile there isn't backed up"); continue; }
            std::string folder=ContentFolderFtp(p.xuid), error;
            if(!ftp.Enters(folder.c_str())) {
                if(std::find(p.on.begin(),p.on.end(),std::string(c.text))!=p.on.end()) notes.push_back(p.name+"'s profile isn't on "+ConsoleWord(c)+" any more");
                SetOn(p,c.text,false);
                continue;
            }
            SetOn(p,c.text,true);
            if(std::find(touched.begin(),touched.end(),&c)==touched.end()) touched.push_back(&c);
            std::map<std::string,std::string> files;
            if(!ReadTree(ftp,folder,std::string(),files,error)) { failed.push_back(p.name+" on "+ConsoleWord(c)+": "+error); continue; }
            ProfileCopy copy;
            if(!KeepProfileCopy(p,c,o,files,copy,error)) { failed.push_back(p.name+" on "+ConsoleWord(c)+": "+error); continue; }
            ++kept;
            XboxLog(c,"%s's profile %s (%s) and saves kept as %s.",p.name.c_str(),p.gamertag.c_str(),p.xuid.c_str(),copy.file.c_str());
        }
        KeepGuestProfile(p);
    }
    MarkProfilesOn(touched,o);
    std::string result=Count(kept,"copy","copies")+" kept in "+config::FromUtf8(ProfilesFolder(o));
    for(size_t i=0;i<notes.size();++i) result+=". "+notes[i];
    Log("Profiles backed up: %s.",result.c_str());
    std::lock_guard<std::mutex> hold(GuestLock);
    Work.running=false; Work.step.clear(); Work.at=(long long)time(NULL);
    Work.result=result+".";
    Work.error.clear();
    for(size_t i=0;i<failed.size();++i) Work.error+=(i ? " " : "")+failed[i]+".";
}

// The seated guests' profiles to their consoles, after a spin or a swap: on
// each console, each guest seated there whose profile it hasn't got gets a
// copy, from a console that has it (the one that made it first) or else the
// copy kept on this computer, so they can sign in at once. A console that
// shows the party wheel takes it through the wheel app's FTP server (party/
// ftp.h); one opening the wheel is waited for (Aurora is closing then);
// otherwise Aurora's FTP server, if Aurora is on screen. Guests who have no
// profile yet are noted: the LAN party page makes them (MakeGuestProfiles).
// SeatPushes tells the wheel app and the page how it goes.
enum { SeatWheelWaitSeconds = 45, SeatWorkWaitSeconds = 600 };
std::mutex SeatPushRunLock;
bool SeatPushRunning=false, SeatPushAgain=false;  // Under SeatPushRunLock.

std::string OneLine(std::string text) {
    for(size_t i=0;i<text.size();++i) if(text[i]=='\t' || text[i]=='\r' || text[i]=='\n') text[i]=' ';
    return text;
}
void SeatPushSet(const std::string& address, const std::string& state, int done, int total, const std::string& now, const std::string& note) {
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        SeatProfiles& s=SeatPushes[address];
        s.state=state; s.done=done; s.total=total; s.now=now; s.note=OneLine(note);
    }
    PartyNews();
}
// One guest's content folder: from the other consoles that have it (the
// one that made it first), else the best copy kept here.
// One guest's content folder from the console at address.
bool ProfileFilesOn(const GuestProfile& p, const std::string& address, const Options& o, std::map<std::string,std::string>& files, std::string& error) {
    files.clear();
    Console* c=ConsoleIfKnown(inet_addr(address.c_str()));
    if(!c) { error=address+" hasn't used NetDisc360 since it started"; return false; }
    Busy busy(c);
    FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
    std::string why;
    if(ftp.Open() && ReadTree(ftp,ContentFolderFtp(p.xuid),std::string(),files,why)) return true;
    error=why.empty() ? std::string(ftp.Error()) : why;
    XboxLog(*c,"couldn't give %s's profile to copy: %s",p.name.c_str(),error.c_str());
    return false;
}
// from: the console it came from ("" for the copy on this computer).
bool SeatProfileFiles(const GuestProfile& p, const std::string& skip, const Options& o, std::map<std::string,std::string>& files, std::string& error, std::string* came = NULL) {
    // The newest progress first (where they played last), then the one that made it.
    std::vector<std::string> from;
    for(size_t i=0;i<p.on.size();++i) if(p.on[i]!=skip && p.on[i]!=p.playedOn) from.insert(p.on[i]==p.madeOn ? from.begin() : from.end(),p.on[i]);
    if(!p.playedOn.empty() && p.playedOn!=skip && std::find(p.on.begin(),p.on.end(),p.playedOn)!=p.on.end()) from.insert(from.begin(),p.playedOn);
    for(size_t i=0;i<from.size();++i) {
        std::string why;
        if(ProfileFilesOn(p,from[i],o,files,why)) { if(came) *came=from[i]; return true; }
    }
    if(came) came->clear();
    std::vector<ProfileCopy> copies=ProfileCopies(KitPath(ProfilesFolder(o),p.xuid));
    const ProfileCopy* best=BestProfileCopy(copies);
    if(best && OpenProfileCopy(o,*best,files,error)) return true;
    if(error.empty()) error="no console with it answers, and there's no copy of it on this computer";
    return false;
}
// Whether guest g is signed in on console c: on its party screen (seated
// there), or as its Aurora says. Their profile there is never written then.
bool SignedInHere(const GuestProfile& g, const std::string& address, const Console& c, const Options& o) {
    Party p=CurrentParty();
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        std::vector<const PartySignInRecord*> in=SignedIn(p,address);
        for(size_t i=0;i<in.size();++i) if(in[i] && SameName(in[i]->name,g.name)) return true;
    }
    return SignedIn(c,o,g.xuid)==1;
}
void PushSeatsOnce() {
    Options o=Current();
    Party p=CurrentParty();
    Seats seats=p.drawn ? p.seats : Seats();
    {
        // Consoles out of the party, with no one seated, have nothing coming.
        std::lock_guard<std::mutex> hold(GuestLock);
        for(std::map<std::string,SeatProfiles>::iterator i=SeatPushes.begin();i!=SeatPushes.end();) {
            bool seated=std::find(p.consoles.begin(),p.consoles.end(),i->first)!=p.consoles.end();
            for(size_t k=0;k<seats.size();++k) if(seats[k].first==i->first && !seats[k].second.empty()) seated=true;
            if(seated) ++i; else SeatPushes.erase(i++);
        }
    }
    // What each console needs: its guests' records; those without a profile are noted.
    struct ConsoleTodo { std::string address; std::vector<GuestProfile> guests; std::string none; };
    std::vector<ConsoleTodo> todo;
    std::vector<GuestProfile> records=GuestProfilesNow();
    bool any=false;
    for(size_t i=0;i<records.size();++i) if(!records[i].xuid.empty()) any=true;
    // A party without guest profiles: nothing to say.
    if(!any) { std::lock_guard<std::mutex> hold(GuestLock); SeatPushes.clear(); return; }
    // Every party console gets every profile of the guests here (Marcus: so
    // anyone can go to another console later), its seated guests' first.
    std::vector<std::string> consoles=p.consoles, here=GuestsHere(p);
    for(size_t k=0;k<seats.size();++k)
        if(!seats[k].second.empty() && std::find(consoles.begin(),consoles.end(),seats[k].first)==consoles.end()) consoles.push_back(seats[k].first);
    for(size_t k=0;k<consoles.size();++k) {
        Team seated;
        for(size_t s=0;s<seats.size();++s) if(seats[s].first==consoles[k]) seated=seats[s].second;
        ConsoleTodo t;
        t.address=consoles[k];
        std::vector<std::string> none;
        for(size_t i=0;i<seated.size();++i) {
            GuestProfile* r=GuestProfileNamed(records,seated[i]);
            if(r && !r->xuid.empty()) t.guests.push_back(*r); else none.push_back(seated[i]);
        }
        for(size_t i=0;i<here.size();++i) {
            if(std::find(seated.begin(),seated.end(),here[i])!=seated.end()) continue;
            GuestProfile* r=GuestProfileNamed(records,here[i]);
            if(r && !r->xuid.empty()) t.guests.push_back(*r);
        }
        for(size_t i=0;i<none.size();++i) t.none+=(i ? (i+1==none.size() ? " and " : ", ") : "")+none[i];
        if(!none.empty()) t.none+=(none.size()==1 ? " has" : " have")+std::string(" no profile yet (the LAN party page makes them)");
        SeatPushSet(t.address,t.guests.empty() ? "ready" : "copying",0,int(t.guests.size()),"",t.none);
        if(!t.guests.empty()) todo.push_back(t);
    }
    if(todo.empty()) return;
    // One piece of profile work at a time (Work): after the page's, if one runs.
    for(double until=Now()+SeatWorkWaitSeconds;;Sleep(1000)) {
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            if(!Work.running) { Work=ProfileWork(); Work.running=true; Work.what="copy to the seats"; Work.at=(long long)time(NULL); break; }
        }
        if(Now()>until) {
            for(size_t k=0;k<todo.size();++k) SeatPushSet(todo[k].address,"failed",0,int(todo[k].guests.size()),"","The guest profiles were busy for too long; swap or spin again.");
            return;
        }
    }
    int copied=0, had=0, updated=0;
    std::vector<std::string> failed;
    for(size_t k=0;k<todo.size();++k) {
        ConsoleTodo& t=todo[k];
        Console* c=ConsoleIfKnown(inet_addr(t.address.c_str()));
        int total=int(t.guests.size()), done=0;
        if(!c) { SeatPushSet(t.address,"failed",0,total,"","That console hasn't used NetDisc360 since it started."); continue; }
        std::string word=ConsoleWord(*c);
        // The wheel app (waited for when it was just opened); else Aurora, if it's on screen.
        bool wheel=false;
        for(double until=Now()+SeatWheelWaitSeconds;!(wheel=ShowsWheel(t.address)) && Now()<until && WheelOpening(t.address,SeatWheelWaitSeconds+15);) Sleep(500);
        if(!wheel) {
            AuroraWeb aurora(c->address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,4);
            if(!aurora.InAurora()) {
                SeatPushSet(t.address,"failed",0,total,"",word+" shows neither the wheel nor Aurora, so its profiles come with the next spin or swap.");
                failed.push_back(word+": not reachable");
                continue;
            }
        }
        std::string note=t.none, problem;
        for(size_t i=0;i<t.guests.size();++i) {
            GuestProfile& g=t.guests[i];
            SeatPushSet(t.address,"copying",done,total,g.name,note);
            {
                std::lock_guard<std::mutex> hold(GuestLock);
                Work.step="Copying "+g.name+"'s profile to "+word;
            }
            std::string error;
            Busy busy(c);
            FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),20);
            if(!ftp.Open()) { problem=std::string("its FTP server doesn't answer: ")+ftp.Error(); break; }
            if(ftp.Enters(ContentFolderFtp(g.xuid).c_str())) {
                // There already (or still from an earlier party).
                ++done;
                if(std::find(g.on.begin(),g.on.end(),t.address)==g.on.end()) MarkProfileOn(g,t.address,false);
                // Progress follows the player: older than where they played
                // last, it's brought up to date (not while they're signed in here).
                std::string newer=NewerOn(g.name,t.address);
                if(newer.empty() || SignedInHere(g,t.address,*c,o)) { ++had; continue; }
                ftp.Close();
                std::map<std::string,std::string> files;
                Console* from=ConsoleIfKnown(inet_addr(newer.c_str()));
                std::string fromWord=from ? ConsoleWord(*from) : newer;
                SeatPushSet(t.address,"copying",done-1,total,g.name,note);
                if(!ProfileFilesOn(g,newer,o,files,error)) {
                    ++had;
                    XboxLog(*c,"keeps its older copy of %s's profile for now: %s, with their newest progress, gave none (%s).",g.name.c_str(),fromWord.c_str(),error.c_str());
                    continue;
                }
                if(!ftp.Open() || !WriteTree(ftp,ContentFolderFtp(g.xuid),files,error)) {
                    problem="Couldn't bring "+g.name+"'s profile up to date: "+(error.empty() ? std::string(ftp.Error()) : error);
                    --done;
                    continue;
                }
                ftp.Close();
                ++updated;
                MarkProfileOn(g,t.address);
                XboxLog(*c,"has %s's newest progress now (from %s).",g.name.c_str(),fromWord.c_str());
                continue;
            }
            ftp.Close();
            std::map<std::string,std::string> files;
            std::string came;
            if(!SeatProfileFiles(g,t.address,o,files,error,&came)) { problem=g.name+"'s profile: "+error; continue; }
            if(!ftp.Open() || !WriteTree(ftp,ContentFolderFtp(g.xuid),files,error)) {
                problem="Couldn't copy "+g.name+"'s profile: "+(error.empty() ? std::string(ftp.Error()) : error);
                continue;
            }
            ftp.Close();
            ++done; ++copied;
            MarkProfileOn(g,t.address,came.empty() || g.playedOn.empty() || came==g.playedOn);
            XboxLog(*c,"has %s's guest profile (%s) now%s.",g.name.c_str(),g.gamertag.c_str(),wheel ? ", through the party wheel" : "");
        }
        if(!problem.empty()) {
            XboxLog(*c,"didn't get every guest's profile: %s",problem.c_str());
            failed.push_back(word+": "+problem);
            note=problem+(note.empty() ? "" : ". "+note);
        }
        SeatPushSet(t.address,done==total ? "ready" : "failed",done,total,"",note);
    }
    std::string result=Count(copied,"profile copied","profiles copied")+" to the party's consoles ("+Number(had)+" there already"+(updated ? ", "+Number(updated)+" brought up to date" : std::string())+")";
    Log("Guest profiles for the party's consoles: %s.%s%s",result.c_str(),failed.empty() ? "" : " ",failed.empty() ? "" : failed[0].c_str());
    std::lock_guard<std::mutex> hold(GuestLock);
    Work.running=false; Work.step.clear(); Work.at=(long long)time(NULL);
    Work.result=result+".";
    Work.error.clear();
    for(size_t i=0;i<failed.size();++i) Work.error+=(i ? " " : "")+failed[i]+".";
}
// Runs PushSeatsOnce on a thread of its own; asked again meanwhile, once more after.
void PushSeatProfilesSoon() {
    {
        std::lock_guard<std::mutex> hold(SeatPushRunLock);
        SeatPushAgain=true;
        if(SeatPushRunning) return;
        SeatPushRunning=true;
    }
    std::thread([]() {
        for(;;) {
            {
                std::lock_guard<std::mutex> hold(SeatPushRunLock);
                if(!SeatPushAgain) { SeatPushRunning=false; return; }
                SeatPushAgain=false;
            }
            PushSeatsOnce();
        }
    }).detach();
}

// New names on the guest list get their profile without being asked
// (Marcus: as soon as the name is written): MakeGuestProfiles for every
// name that has none, once the list has been still for a few seconds, and
// then each seated guest's profile goes to their console. Tried again
// a minute later while a name has none (no console in Aurora, say), at most
// AutoMakeTries times for the same names.
enum { AutoMakeTries = 3, AutoMakeRetrySeconds = 60 };
std::mutex AutoMakeLock;
double AutoMakeAt=0;          // Under AutoMakeLock.
bool AutoMakeRunning=false;
std::vector<std::string> GuestsWithoutProfile() {
    Party p=CurrentParty();
    std::vector<GuestProfile> records=GuestProfilesNow();
    std::vector<std::string> names;
    // Only those here: the list keeps every guest from party to party
    // (Marcus: they don't join every time), and one who isn't here needs none.
    for(size_t i=0;i<p.guests.size();++i) {
        if(!p.guests[i].here) continue;
        GuestProfile* r=GuestProfileNamed(records,p.guests[i].name);
        if(!r || r->xuid.empty()) names.push_back(p.guests[i].name);
    }
    return names;
}
void MakeProfilesSoon(double seconds) {
    if(!Current().autoProfiles) return;
    std::lock_guard<std::mutex> hold(AutoMakeLock);
    AutoMakeAt=Now()+seconds;
    if(AutoMakeRunning) return;
    AutoMakeRunning=true;
    std::thread([]() {
        std::vector<std::string> tried;
        int tries=0;
        for(;;Sleep(1000)) {
            {
                std::lock_guard<std::mutex> hold(AutoMakeLock);
                if(Now()<AutoMakeAt) continue;
            }
            std::vector<std::string> names=GuestsWithoutProfile();
            if(names!=tried) { tried=names; tries=0; }
            if(names.empty() || tries>=AutoMakeTries) { std::lock_guard<std::mutex> hold(AutoMakeLock); AutoMakeRunning=false; return; }
            bool start=false;
            {
                std::lock_guard<std::mutex> hold(GuestLock);
                if(!Work.running) { Work=ProfileWork(); Work.running=true; Work.what="make"; Work.at=(long long)time(NULL); start=true; }
            }
            if(start) {
                ++tries;
                Log("Guest profiles: making %s for the names on the guest list.",Count(int(names.size()),"profile","profiles").c_str());
                MakeGuestProfiles(names);
                // Then to the seats, now that there are more to copy.
                PushSeatProfilesSoon();
            }
            std::lock_guard<std::mutex> hold(AutoMakeLock);
            AutoMakeAt=Now()+(start ? AutoMakeRetrySeconds : 5);
        }
    }).detach();
}

// The guests' stats -----------------------------------------------------------

std::vector<std::string> GuestsAt(const std::string& address) {
    Party p=CurrentParty();
    std::vector<std::string> out;
    if(!p.active) return out;
    {
        std::lock_guard<std::mutex> hold(PartyLock);
        std::map<std::string,std::vector<PartySignInRecord> >::const_iterator in=SignIns.find(address);
        if(in!=SignIns.end()) for(size_t i=0;i<in->second.size();++i) out.push_back(in->second[i].name);
    }
    if(out.empty() && p.drawn)
        for(size_t i=0;i<p.seats.size();++i) if(p.seats[i].first==address) out=p.seats[i].second;
    return out;
}

void GuestsPlayed(const std::string& address, double seconds, const std::string& game) {
    std::vector<std::string> names=GuestsAt(address);
    if(names.empty() || seconds<30) return;  // Less is a game that didn't start, not a game played.
    {
        std::lock_guard<std::mutex> hold(StatsLock);
        for(size_t i=0;i<names.size();++i) {
            GuestStats& g=StatsOf(names[i]);
            g.playSeconds+=(long long)seconds; ++g.plays; g.lastGame=game;
        }
    }
    Save();
}

// Reads the gamerscore and achievements of the named guests' profiles on
// the console at address (over Aurora's FTP server, or the party wheel's),
// for those whose profile is on it. The most a console has is kept.
// Returns how many were read.
int ReadGuestStats(const std::string& address, const std::vector<std::string>& names) {
    Console* c=ConsoleIfKnown(inet_addr(address.c_str()));
    if(!c || names.empty()) return 0;
    Options o=Current();
    Party p=CurrentParty();
    std::vector<GuestProfile> records=GuestProfilesNow();
    std::vector<std::pair<std::string,std::string> > wanted;  // Name, XUID.
    for(size_t i=0;i<names.size();++i) {
        GuestProfile* r=GuestProfileNamed(records,names[i]);
        if(r && !r->xuid.empty() && std::find(r->on.begin(),r->on.end(),address)!=r->on.end()) wanted.push_back(std::make_pair(names[i],r->xuid));
    }
    if(wanted.empty()) return 0;
    Busy busy(c);
    FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) return 0;
    int read=0;
    std::vector<std::pair<std::string,int> > earned;  // For the live feed.
    for(size_t i=0;i<wanted.size();++i) {
        std::vector<unsigned char> data;
        if(!ftp.Retrieve(ProfilePackageFtp(wanted[i].second).c_str(),data,size_t(64)<<20)) continue;
        ProfileStats stats;
        if(!ReadProfileStats(std::string(data.begin(),data.end()),stats) || stats.gamerscore<0) continue;
        bool here=false;
        for(size_t k=0;k<p.guests.size();++k) if(p.guests[k].here && SameName(p.guests[k].name,wanted[i].first)) here=true;
        std::lock_guard<std::mutex> hold(StatsLock);
        GuestStats& g=StatsOf(wanted[i].first);
        if(p.active && here && g.partyStart<0) g.partyStart=g.gamerscore>=0 ? g.gamerscore : stats.gamerscore;
        if(p.active && here && g.gamerscore>=0 && stats.gamerscore>g.gamerscore) earned.push_back(std::make_pair(wanted[i].first,stats.gamerscore-g.gamerscore));
        g.gamerscore=std::max(g.gamerscore,stats.gamerscore);
        g.achievements=std::max(g.achievements,stats.achievements);
        g.readAt=(long long)time(NULL);
        ++read;
    }
    if(read) Save();
    for(size_t i=0;i<earned.size();++i) PartyFeed("score","%s earned %d G",earned[i].first.c_str(),earned[i].second);
    return read;
}

void GuestStatsSoon(const std::string& address, double seconds) {
    std::thread([address,seconds]() {
        Sleep(DWORD(seconds*1000));
        ReadGuestStats(address,GuestsAt(address));
    }).detach();
}

// POST /api/party/stats: reads every guest's gamerscore again, from each
// console their profile is on (those that answer), in the background.
void RefreshGuestStats(web::Reply& out) {
    if(StatsReading.exchange(true)) { out.body="{\"ok\":true,\"already\":true}"; return; }
    std::thread([]() {
        Party p=CurrentParty();
        std::vector<GuestProfile> records=GuestProfilesNow();
        std::map<std::string,std::vector<std::string> > byConsole;
        for(size_t i=0;i<p.guests.size();++i) {
            GuestProfile* r=GuestProfileNamed(records,p.guests[i].name);
            if(r) for(size_t k=0;k<r->on.size();++k) byConsole[r->on[k]].push_back(p.guests[i].name);
        }
        std::vector<std::thread> reads;
        for(std::map<std::string,std::vector<std::string> >::const_iterator i=byConsole.begin();i!=byConsole.end();++i) {
            std::string address=i->first; std::vector<std::string> names=i->second;
            reads.push_back(std::thread([address,names]() { ReadGuestStats(address,names); }));
        }
        for(size_t i=0;i<reads.size();++i) reads[i].join();
        StatsReading=false;
        PartyNews();
    }).detach();
    out.body="{\"ok\":true}";
}

// GET /api/party/profiles: the guests' profiles (every guest on the list,
// and any other the server made that is still on a console or kept), each
// with its consoles and kept copies, and the work under way.
void GuestProfilesJson(web::Reply& out) {
    Options o=Current();
    Party party=CurrentParty();
    std::vector<GuestProfile> records=GuestProfilesNow();
    ProfileWork work;
    { std::lock_guard<std::mutex> hold(GuestLock); work=Work; }
    std::vector<std::string> taken;
    for(size_t i=0;i<records.size();++i) taken.push_back(records[i].gamertag);
    std::vector<GuestProfile> list;
    for(size_t i=0;i<party.guests.size();++i) {
        GuestProfile* had=GuestProfileNamed(records,party.guests[i].name);
        GuestProfile p;
        if(had) p=*had;
        else { p.name=party.guests[i].name; p.gamertag=GuestGamertag(p.name,taken); taken.push_back(p.gamertag); }
        list.push_back(p);
    }
    for(size_t i=0;i<records.size();++i) if(GuestNamed(party,records[i].name).empty() && !records[i].xuid.empty()) list.push_back(records[i]);
    web::Json j;
    j.Open('{').Key("work").Open('{').Set("running",work.running).Set("what",work.what).Set("step",work.step).Set("result",work.result)
     .Set("error",work.error).Set("at",work.at).Close('}').Set("folder",config::FromUtf8(ProfilesFolder(o))).Key("profiles").Open('[');
    for(size_t i=0;i<list.size();++i) {
        const GuestProfile& p=list[i];
        std::vector<ProfileCopy> copies=p.xuid.empty() ? std::vector<ProfileCopy>() : ProfileCopies(KitPath(ProfilesFolder(o),p.xuid));
        const ProfileCopy* best=BestProfileCopy(copies);
        j.Open('{').Set("name",p.name).Set("gamertag",p.gamertag).Set("xuid",p.xuid).Set("guest",!GuestNamed(party,p.name).empty())
         .Set("made",p.made).Set("madeOn",p.madeOn).Key("on").Open('[');
        for(size_t k=0;k<p.on.size();++k) j.String(p.on[k]);
        j.Close(']').Set("copies",int(copies.size())).Key("best");
        if(best) j.Open('{').Set("gamerscore",best->gamerscore).Set("achievements",best->achievements).Set("time",best->time).Set("console",best->console).Close('}');
        else j.Null();
        j.Close('}');
    }
    out.body=j.Close(']').Close('}').Text();
}

// POST /api/party/profiles {action, names?}: make (every guest on the list,
// or names: a profile on every console, a kept one put back), remove (keep
// a copy, then remove them from the consoles; every one made, or names) or
// forget (a record of one on no console: its kept copies stay).
void GuestProfilesChange(const web::Value& v, web::Reply& out) {
    std::string action;
    Text(v,"action",action);
    std::vector<std::string> names;
    const web::Value* list=v.Get("names");
    if(list && !Strings(*list,names)) { out.Error(400,"names is a list of guests' names."); return; }
    Party party=CurrentParty();
    std::vector<GuestProfile> records=GuestProfilesNow();
    if(action=="forget") {
        if(names.size()!=1) { out.Error(400,"Name the one to forget."); return; }
        std::lock_guard<std::mutex> hold(GuestLock);
        GuestProfile* p=GuestProfileNamed(GuestProfiles,names[0]);
        if(!p) { out.Error(404,"There's no profile for "+names[0]+"."); return; }
        if(!p->on.empty()) { out.Error(409,"It's still on a console: remove it first."); return; }
        GuestProfiles.erase(GuestProfiles.begin()+(p-&GuestProfiles[0]));
    } else if(action=="make" || action=="remove") {
        bool make=action=="make";
        if(!list) {
            if(make) for(size_t i=0;i<party.guests.size();++i) names.push_back(party.guests[i].name);
            else for(size_t i=0;i<records.size();++i) if(!records[i].xuid.empty()) names.push_back(records[i].name);
        }
        for(size_t i=0;i<names.size();++i) {
            bool known=make ? !GuestNamed(party,names[i]).empty() : GuestProfileNamed(records,names[i])!=NULL;
            if(!known) { out.Error(400,names[i]+(make ? " isn't on the guest list." : " has no guest profile.")); return; }
        }
        if(names.empty()) { out.Error(400,make ? "The guest list is empty." : "There are no guest profiles to remove."); return; }
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            if(Work.running) { out.Error(409,"The guest profiles are busy: "+(Work.step.empty() ? Work.what : Work.step)+"."); return; }
            Work=ProfileWork();
            Work.running=true; Work.what=action; Work.at=(long long)time(NULL);
        }
        if(make) std::thread(MakeGuestProfiles,names).detach();
        else std::thread(RemoveGuestProfiles,names).detach();
        Log("Guest profiles: %s for %s (asked on the dashboard).",make ? "making" : "removing",Count(int(names.size()),"guest","guests").c_str());
    } else { out.Error(400,"Send action make, remove or forget."); return; }
    Save();
    GuestProfilesJson(out);
}

// The users page (Marcus 2026-11-03: a users or gamertags function apart
// from the LAN party, so each one's profile and saves follow them) -------

// Names off the party's guest list (a user removed), and names changed there
// (a user renamed on another computer), with their rules.
void PartyNamesChanged(const std::vector<std::string>& dropped, const std::vector<std::pair<std::string,std::string> >& renamed) {
    if(dropped.empty() && renamed.empty()) return;
    {
        std::lock_guard<std::mutex> change(PartyChangeLock);
        std::lock_guard<std::mutex> hold(PartyLock);
        Party& p=TheParty;
        for(size_t i=p.guests.size();i-->0;)
            for(size_t k=0;k<dropped.size();++k) if(SameName(p.guests[i].name,dropped[k])) { p.guests.erase(p.guests.begin()+long(i)); break; }
        for(size_t k=0;k<renamed.size();++k) {
            for(size_t i=0;i<p.guests.size();++i) if(SameName(p.guests[i].name,renamed[k].first)) p.guests[i].name=renamed[k].second;
            for(size_t i=0;i<p.together.size();++i) {
                if(SameName(p.together[i].first,renamed[k].first)) p.together[i].first=renamed[k].second;
                if(SameName(p.together[i].second,renamed[k].first)) p.together[i].second=renamed[k].second;
            }
            for(size_t i=0;i<p.apart.size();++i) {
                if(SameName(p.apart[i].first,renamed[k].first)) p.apart[i].first=renamed[k].second;
                if(SameName(p.apart[i].second,renamed[k].first)) p.apart[i].second=renamed[k].second;
            }
        }
        TidyParty(p);
    }
    PartyNews();
}

// users.h's MergeUsersFile (defined after this namespace, as nia's, so any file can call it).
bool MergeUsersFileHere(const std::string& text, std::string& error) {
    std::vector<User> other;
    ReadUsers(text,other);
    if(other.empty() && text.find("[Users]")==std::string::npos) { error="That isn't a NetDisc360 users file (users.ini)."; return false; }
    Party party=CurrentParty();
    std::vector<GuestStats> stats=GuestStatsNow();
    std::vector<User> changedUsers;
    std::vector<std::string> dropped;
    std::vector<std::pair<std::string,std::string> > renamed;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        RefreshUsers(party,stats);
        std::map<std::string,std::string> namesBefore;
        for(size_t i=0;i<Users.size();++i) if(!Users[i].removed) namesBefore[Users[i].id]=Users[i].name;
        std::vector<std::string> ids=MergeUsers(Users,other,(long long)time(NULL));
        for(size_t i=0;i<ids.size();++i) {
            User* u=UserWithId(Users,ids[i]);
            if(!u) continue;
            std::map<std::string,std::string>::const_iterator was=namesBefore.find(u->id);
            if(u->removed) {
                // Removed on another computer: its record goes, unless its profile is on a console here.
                if(was==namesBefore.end()) continue;
                GuestProfile* p=GuestProfileNamed(GuestProfiles,was->second);
                if(p && !p->on.empty()) { u->removed=0; u->changed=(long long)time(NULL)+1; continue; }
                if(p) GuestProfiles.erase(GuestProfiles.begin()+(p-&GuestProfiles[0]));
                dropped.push_back(was->second);
                UsersSaved[u->id]=UserContent(*u);
                continue;
            }
            if(was!=namesBefore.end() && was->second!=u->name) {
                renamed.push_back(std::make_pair(was->second,u->name));
                GuestProfile* p=GuestProfileNamed(GuestProfiles,was->second);
                if(p && !GuestProfileNamed(GuestProfiles,u->name)) p->name=u->name;
            }
            UserIntoRecords(*u);
            UsersSaved[u->id]=UserContent(*u);
            changedUsers.push_back(*u);
        }
    }
    {
        std::lock_guard<std::mutex> hold(StatsLock);
        for(size_t i=0;i<renamed.size();++i)
            for(size_t k=0;k<GuestStatsList.size();++k) if(SameName(GuestStatsList[k].name,renamed[i].first)) GuestStatsList[k].name=renamed[i].second;
        for(size_t i=0;i<dropped.size();++i)
            for(size_t k=GuestStatsList.size();k-->0;) if(SameName(GuestStatsList[k].name,dropped[i])) GuestStatsList.erase(GuestStatsList.begin()+long(k));
        for(size_t i=0;i<changedUsers.size();++i) UserIntoStats(changedUsers[i]);
    }
    PartyNamesChanged(dropped,renamed);
    Save();
    Log("Users: merged another computer's users (%s changed here).",Count(int(changedUsers.size()+dropped.size()),"user","users").c_str());
    return true;
}

// GET /api/users: every user (not removed), with their profile, the consoles
// it's on, their stats and the copies kept here, and the work under way.
void UsersJson(web::Reply& out) {
    Options o=Current();
    Party party=CurrentParty();
    std::vector<GuestStats> stats=GuestStatsNow();
    std::vector<User> users;
    std::vector<GuestProfile> records;
    ProfileWork work;
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        RefreshUsers(party,stats);
        users=Users; records=GuestProfiles; work=Work;
    }
    std::vector<std::string> taken;
    for(size_t i=0;i<records.size();++i) taken.push_back(records[i].gamertag);
    web::Json j;
    j.Open('{').Key("work").Open('{').Set("running",work.running).Set("what",work.what).Set("step",work.step).Set("result",work.result)
     .Set("error",work.error).Set("at",work.at).Close('}').Set("folder",config::FromUtf8(ProfilesFolder(o))).Set("file",config::FromUtf8(UsersPath(o.configPath)))
     .Key("users").Open('[');
    for(size_t i=0;i<users.size();++i) {
        const User& u=users[i];
        if(u.removed) continue;
        GuestProfile* p=GuestProfileNamed(records,u.name);
        std::string gamertag=p ? p->gamertag : std::string();
        if(gamertag.empty()) { gamertag=GuestGamertag(u.name,taken); taken.push_back(gamertag); }
        std::string guest=GuestNamed(party,u.name);
        bool here=false;
        for(size_t k=0;k<party.guests.size();++k) if(SameName(party.guests[k].name,u.name)) here=party.guests[k].here;
        std::vector<ProfileCopy> copies=u.xuid.empty() ? std::vector<ProfileCopy>() : ProfileCopies(KitPath(ProfilesFolder(o),u.xuid));
        const ProfileCopy* best=BestProfileCopy(copies);
        j.Open('{').Set("id",u.id).Set("name",u.name).Set("gamertag",gamertag).Set("xuid",u.xuid).Set("made",u.made).Set("adopted",u.adopted)
         .Set("madeOn",p ? p->madeOn : std::string()).Set("playedOn",p ? p->playedOn : std::string()).Set("changed",u.changed)
         .Set("guest",!guest.empty()).Set("here",here).Key("on").Open('[');
        for(size_t k=0;p && k<p->on.size();++k) j.String(p->on[k]);
        j.Close(']').Key("stale").Open('[');
        for(size_t k=0;p && k<p->stale.size();++k) j.String(p->stale[k]);
        j.Close(']').Key("stats").Open('{').Set("gamerscore",u.gamerscore).Set("achievements",u.achievements).Set("readAt",u.readAt)
         .Set("playSeconds",u.playSeconds).Set("plays",u.plays).Set("parties",u.parties).Set("lastParty",u.lastParty).Set("lastGame",u.lastGame).Close('}')
         .Set("copies",int(copies.size())).Set("newest",copies.empty() ? 0LL : copies[0].time).Key("best");
        if(best) j.Open('{').Set("gamerscore",best->gamerscore).Set("achievements",best->achievements).Set("time",best->time).Set("console",best->console).Close('}');
        else j.Null();
        j.Close('}');
    }
    out.body=j.Close(']').Close('}').Text();
}

// POST /api/users {action, ...}: add {name}; remove {id} (their profile must
// be on no console: its kept copies stay); adopt {console, xuid, gamertag,
// name?} (a profile someone made on a console becomes a user's); import
// {text} (another computer's users.ini, merged in).
void UsersChange(const web::Value& v, web::Reply& out) {
    std::string action, name, id, error;
    Text(v,"action",action);
    if(action=="add") {
        Text(v,"name",name);
        if(!CleanName(name,1,GuestNameMost,"The name",name,error)) { out.Error(400,error); return; }
        std::lock_guard<std::mutex> hold(GuestLock);
        if(UserNamed(Users,name)) { out.Error(409,"There's a user called "+name+" already."); return; }
        if(Users.size()>=UsersMost) { out.Error(409,"NetDisc360 keeps "+Number(UsersMost)+" users at most."); return; }
        UserFor(name);
    } else if(action=="remove") {
        Text(v,"id",id);
        std::string named;
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            User* u=UserWithId(Users,id);
            if(!u || u->removed) { out.Error(404,"There's no such user."); return; }
            GuestProfile* p=GuestProfileNamed(GuestProfiles,u->name);
            if(p && !p->xuid.empty() && !p->on.empty()) {
                std::string where;
                for(size_t k=0;k<p->on.size();++k) {
                    Console* c=ConsoleIfKnown(inet_addr(p->on[k].c_str()));
                    where+=(k ? ", " : "")+(c ? ConsoleWord(*c) : p->on[k]);
                }
                out.Error(409,u->name+"'s profile is still on "+where+": remove it from the consoles first (a copy is kept on this computer).");
                return;
            }
            if(p) GuestProfiles.erase(GuestProfiles.begin()+(p-&GuestProfiles[0]));
            named=u->name;
            u->removed=(long long)time(NULL);
            u->xuid.clear(); u->gamertag.clear(); u->made=0; u->adopted=false;
            u->changed=std::max(u->removed,u->changed+1);
            UsersSaved[u->id]=UserContent(*u);
        }
        {
            std::lock_guard<std::mutex> hold(StatsLock);
            for(size_t k=GuestStatsList.size();k-->0;) if(SameName(GuestStatsList[k].name,named)) GuestStatsList.erase(GuestStatsList.begin()+long(k));
        }
        PartyNamesChanged(std::vector<std::string>(1,named),std::vector<std::pair<std::string,std::string> >());
        Log("Users: %s removed (their kept profile copies stay).",named.c_str());
    } else if(action=="adopt") {
        std::string console, xuidText, gamertag, xuid;
        Text(v,"console",console); Text(v,"xuid",xuidText); Text(v,"gamertag",gamertag); Text(v,"name",name);
        if(!OfflineXuid(xuidText,xuid)) { out.Error(400,"That isn't an offline profile's XUID (16 hex digits starting with E)."); return; }
        if(!ConsoleIfKnown(inet_addr(console.c_str()))) { out.Error(400,console+" isn't a console NetDisc360 knows."); return; }
        if(name.empty()) name=gamertag;
        if(!CleanName(name,1,GuestNameMost,"The name",name,error)) { out.Error(400,error); return; }
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            for(size_t k=0;k<GuestProfiles.size();++k)
                if(GuestProfiles[k].xuid==xuid) { out.Error(409,"That profile is "+GuestProfiles[k].name+"'s already."); return; }
            GuestProfile* p=GuestProfileNamed(GuestProfiles,name);
            if(p && !p->xuid.empty()) { out.Error(409,name+" has a profile already; give this one another name."); return; }
            UserFor(name);
        }
        AdoptGuestProfile(name,strtoull(xuid.c_str(),NULL,16),gamertag,console);
        GuestProfile* got;
        {
            std::lock_guard<std::mutex> hold(GuestLock);
            got=GuestProfileNamed(GuestProfiles,name);
            if(!got || got->xuid!=xuid) { out.Error(409,"That profile couldn't be "+name+"'s."); return; }
        }
        Options o=Current();
        MarkProfilesOn(ConsolesAt(std::vector<std::string>(1,console)),o);
    } else if(action=="import") {
        std::string text;
        Text(v,"text",text);
        if(!MergeUsersFileHere(text,error)) { out.Error(400,error); return; }
    } else { out.Error(400,"Send action add, remove, adopt or import."); return; }
    Save();
    UsersJson(out);
}

// POST /api/users/profiles {action, ids, consoles?}: put (each user's
// profile on the consoles: made if they have none, else their kept copy or
// another console's), backup (a copy of it and their saves kept here) or
// remove (a copy kept, then removed from them). consoles: addresses; without
// it, the party's consoles (or every one) for put, where it is for the others.
void UserProfilesChange(const web::Value& v, web::Reply& out) {
    std::string action;
    Text(v,"action",action);
    std::vector<std::string> ids, consoles, names;
    const web::Value* f=v.Get("ids");
    if(!f || !Strings(*f,ids) || ids.empty()) { out.Error(400,"ids is a list of users' ids."); return; }
    if((f=v.Get("consoles")) && !Strings(*f,consoles)) { out.Error(400,"consoles is a list of consoles' addresses."); return; }
    for(size_t i=0;i<consoles.size();++i)
        if(!ConsoleIfKnown(inet_addr(consoles[i].c_str()))) { out.Error(400,consoles[i]+" isn't a console NetDisc360 knows."); return; }
    if(action!="put" && action!="backup" && action!="remove") { out.Error(400,"Send action put, backup or remove."); return; }
    {
        std::lock_guard<std::mutex> hold(GuestLock);
        for(size_t i=0;i<ids.size();++i) {
            User* u=UserWithId(Users,ids[i]);
            if(!u || u->removed) { out.Error(404,"There's no user with the id "+ids[i]+"."); return; }
            GuestProfile* p=GuestProfileNamed(GuestProfiles,u->name);
            if(action!="put" && (!p || p->xuid.empty())) { out.Error(400,u->name+" has no profile yet."); return; }
            names.push_back(u->name);
        }
        if(Work.running) { out.Error(409,"The profiles are busy: "+(Work.step.empty() ? Work.what : Work.step)+"."); return; }
        Work=ProfileWork();
        Work.running=true; Work.what=action; Work.at=(long long)time(NULL);
    }
    if(action=="put") std::thread(MakeGuestProfilesOn,names,consoles).detach();
    else if(action=="backup") std::thread(BackUpGuestProfiles,names,consoles).detach();
    else std::thread(RemoveGuestProfilesFrom,names,consoles).detach();
    Log("Users: %s %s's profile%s (asked on the dashboard).",action=="put" ? "putting" : action=="backup" ? "backing up" : "removing",
        names.size()==1 ? names[0].c_str() : Count(int(names.size()),"user","users").c_str(),names.size()==1 ? "" : "s");
    UsersJson(out);
}

// The library's games by Title ID: the first one's name, and the listed name
// of each (in lower case, as a console's tiles have them).
void LibraryByTitle(std::map<DWORD,std::string>& names, std::map<DWORD,std::vector<std::string> >& listed) {
    std::lock_guard<std::mutex> hold(GamesListLock);
    for(size_t i=0;i<GamesList.size();++i) {
        const IsoFile& g=GamesList[i];
        if(!g.titleId) continue;
        if(!names.count(g.titleId)) names[g.titleId]=config::ToUtf8(WithoutIso(g.name));
        listed[g.titleId].push_back(Lower(g.name));
    }
}

// GET /api/systemlink: the System Link games (see systemlink.h), each with
// whether it's in the library and which consoles have it (a tile, or
// installed): the party's while it's on, else every console.
void SystemLinkList(web::Reply& out) {
    std::vector<std::string> only=ComparedConsoles();
    std::map<DWORD,std::string> names;
    std::map<DWORD,std::vector<std::string> > listed, on;
    LibraryByTitle(names,listed);
    std::vector<Console*> consoles=AllConsoles();
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        for(size_t k=0;k<(only.empty() ? consoles.size() : only.size());++k)
            for(size_t i=0;i<consoles.size();++i) {
                const Console& c=*consoles[i];
                if(only.empty() ? i!=k : only[k]!=c.text) continue;
                if(only.empty() && c.Forgotten()) continue;
                std::set<DWORD> has;
                for(std::map<DWORD,std::vector<std::string> >::const_iterator t=listed.begin();t!=listed.end();++t)
                    for(size_t n=0;n<t->second.size();++n) if(c.tiles.count(t->second[n])) has.insert(t->first);
                for(size_t n=0;n<c.installed.size();++n) has.insert(c.installed[n].titleId);
                for(std::set<DWORD>::const_iterator t=has.begin();t!=has.end();++t) on[*t].push_back(c.text);
            }
    }
    web::Json j;
    j.Open('{').Set("attribution",SystemLinkAttribution).Key("games").Open('[');
    for(size_t i=0;i<SystemLinkCount;++i) {
        const SystemLinkGame& g=SystemLinkGames[i];
        char title[12]; _snprintf_s(title,sizeof(title),_TRUNCATE,"%08X",g.titleId);
        j.Open('{').Set("titleId",title).Set("name",g.name).Set("platform",g.xbox ? "xbox" : "360").Key("total");
        if(g.total) j.Int(g.total); else j.Null();
        j.Key("perConsole");
        if(g.perConsole) j.Int(g.perConsole); else j.Null();
        std::map<DWORD,std::string>::const_iterator name=names.find(g.titleId);
        j.Set("notes",g.notes).Set("inLibrary",name!=names.end()).Key("game");
        if(name!=names.end()) j.String(name->second); else j.Null();
        j.Key("consoles");
        NamesJson(j,on[g.titleId]);
        j.Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// A time() as ISO 8601 in UTC: 2026-11-01T18:30:00Z.
std::string IsoTime(long long when) {
    time_t t=time_t(when);
    struct tm utc;
#ifdef _WIN32
    if(gmtime_s(&utc,&t)) return std::string();
#else
    if(!gmtime_r(&t,&utc)) return std::string();
#endif
    char text[32];
    strftime(text,sizeof(text),"%Y-%m-%dT%H:%M:%SZ",&utc);
    return text;
}

// GET /api/titleupdates/compare: each console's title updates as last read from its
// Aurora (the party's consoles while it's on, else all), and the library's
// games that any of them has one for: the one each console applies, the
// newest, and whether they differ.
void TitleUpdatesList(web::Reply& out) {
    std::vector<ConsoleUpdates> consoles=UpdatesOf(ComparedConsoles());
    web::Json j;
    j.Open('{').Key("consoles").Open('[');
    for(size_t c=0;c<consoles.size();++c) {
        const ConsoleUpdates& u=consoles[c];
        j.Open('{').Set("address",u.address).Key("read");
        if(u.read) j.String(IsoTime(u.readAt)); else j.Null();
        j.Set("error",u.error).Key("tus").Open('[');
        for(size_t i=0;i<u.updates.size();++i) {
            const TitleUpdate& t=u.updates[i];
            char title[12], media[12];
            _snprintf_s(title,sizeof(title),_TRUNCATE,"%08X",t.titleId);
            _snprintf_s(media,sizeof(media),_TRUNCATE,"%08X",t.mediaId);
            j.Open('{').Set("titleId",title).Set("mediaId",media).Set("baseVersion",(long long)t.baseVersion).Set("version",(long long)t.version);
            j.Set("name",t.name).Set("file",t.file).Set("active",t.active).Close('}');
        }
        j.Close(']').Close('}');
    }
    j.Close(']').Key("games").Open('[');
    std::vector<IsoFile> games;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList; }
    std::set<DWORD> shown;
    for(size_t i=0;i<games.size();++i) {
        const IsoFile& g=games[i];
        if(!g.titleId || shown.count(g.titleId)) continue;
        GameUpdates u=JudgeUpdates(g.titleId,g.mediaId,consoles);
        if(!u.newest) continue;  // No console has one.
        shown.insert(g.titleId);
        char title[12]; _snprintf_s(title,sizeof(title),_TRUNCATE,"%08X",g.titleId);
        j.Open('{').Set("titleId",title).Set("game",config::ToUtf8(WithoutIso(g.name))).Key("byConsole").Open('{');
        for(size_t k=0;k<u.inUse.size();++k) {
            j.Key(u.inUse[k].first.c_str());
            if(u.inUse[k].second) j.Open('{').Set("version",(long long)u.inUse[k].second->version).Set("name",UpdateName(*u.inUse[k].second)).Close('}');
            else j.Null();
        }
        j.Close('}').Key("newest").Open('{').Set("version",(long long)u.newest->version).Set("name",UpdateName(*u.newest)).Close('}');
        j.Set("mismatch",u.mismatch).Close('}');
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// A game's netiso.log from its folder on the console (Aurora's FTP server,
// which answers only while Aurora runs): the last 256 KB.
void GameLog(const std::string& address, const std::string& name, web::Reply& out) {
    std::string error;
    Console* c=AskedConsole(address,error);
    if(!c) { out.Error(400,error); return; }
    std::string folder;
    {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        Options o=Current();
        for(std::map<std::string,std::string>::const_iterator t=c->tiles.begin();t!=c->tiles.end() && folder.empty();++t)
            if(Lower(config::ToUtf8(WithoutIso(t->first)))==Lower(name)) folder=o.xboxFolder+"/"+t->second;
        for(std::map<std::string,std::string>::const_iterator t=c->godTiles.begin();t!=c->godTiles.end() && folder.empty();++t)
            if(Lower(config::ToUtf8(WithoutIso(t->first)))==Lower(name)) folder=t->second;
    }
    if(folder.empty()) { out.Error(400,"That console has no folder for it."); return; }
    Options o=Current();
    std::string path=folder;
    Busy busy(c);
    FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),8);
    std::vector<FtpEntry> files;
    // Listed first: FtpDll answers a missing file late, and the next command with it.
    if(!ftp.List(path.c_str(),files)) { out.Error(400,ftp.Code() ? std::string("Its game folder isn't there.") : "Aurora's FTP server doesn't answer: it runs only while Aurora is on screen."); return; }
    const FtpEntry* log=NULL;
    for(size_t i=0;i<files.size() && !log;++i) if(!files[i].folder && !_stricmp(files[i].name.c_str(),"netiso.log")) log=&files[i];
    web::Json j;
    j.Open('{').Set("folder",config::ToUtf8(folder));
    if(!log) { j.Set("text","").Set("missing",true).Close('}'); out.body=j.Text(); return; }
    std::vector<unsigned char> data;
    if(!ftp.Retrieve((path+"/netiso.log").c_str(),data,4<<20)) { out.Error(400,std::string("Its netiso.log couldn't be read: ")+ftp.Error()+"."); return; }
    const size_t keep=256<<10;
    std::string text(data.begin()+long(data.size()>keep ? data.size()-keep : 0),data.end());
    for(size_t i=0;i<text.size();++i) if((unsigned char)text[i]>126 || ((unsigned char)text[i]<32 && text[i]!='\n' && text[i]!='\r' && text[i]!='\t')) text[i]='?';
    j.Set("text",text).Set("size",(unsigned long long)data.size()).Close('}');
    out.body=j.Text();
}

std::string Scrubbed(const std::string& text) {
    std::string out;
    for(size_t i=0;i<text.size();) {
        // a.b.c.d
        size_t at=i;
        int parts=0;
        while(parts<4) {
            size_t digits=at;
            while(digits<text.size() && digits-at<3 && isdigit((unsigned char)text[digits])) ++digits;
            if(digits==at) break;
            ++parts;
            at=digits;
            if(parts<4) { if(at<text.size() && text[at]=='.') ++at; else break; }
        }
        bool before=i>0 && (isdigit((unsigned char)text[i-1]) || text[i-1]=='.');
        if(parts==4 && !before && (at>=text.size() || !isdigit((unsigned char)text[at]))) { out+="x.x.x.x"; i=at; continue; }
        // \Users\<name>\ or /home/<name>/
        if(!_strnicmp(text.c_str()+i,"\\Users\\",7) || !strncmp(text.c_str()+i,"/home/",6)) {
            char slash=text[i];
            size_t name=i+(slash=='/' ? 6 : 7), end=text.find(slash,name);
            out+=text.substr(i,name-i)+"(user)";
            i=end==std::string::npos ? text.size() : end;
            continue;
        }
        out+=text[i++];
    }
    return out;
}

// What the server can tell about its own setup. The page adds each console's
// checks (CheckConsole), and makes the report from both, scrubbed too.
void SetupCheck(web::Reply& out) {
    Options o=Current();
    std::vector<IsoFile> games;
    bool scanned;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=GamesList; scanned=GamesScanned; }
    int kinds[DiscCso+1]={}, found=0, open=0;  // DiscCso is the last DiscKind.
    for(size_t i=0;i<games.size();++i) ++kinds[games[i].kind];
    for(size_t i=0;i<o.folders.size();++i) if(config::IsFolder(o.folders[i])) ++found;
    { std::lock_guard<std::mutex> hold(DuplicatesLock); for(size_t i=0;i<Conflicts.size();++i) open+=Conflicts[i].open; }
    std::vector<std::string> networks=NetworkCategories();
    bool publicNetwork=std::find(networks.begin(),networks.end(),"public")!=networks.end();
    web::Json j;
    j.Open('{').Set("version",NETDISC_VERSION).Set("runs",UpdateHow()).Set("scanned",scanned);
    j.Set("folders",int(o.folders.size())).Set("foldersFound",found).Set("games",int(games.size()));
    j.Set("iso",kinds[DiscIso]).Set("god",kinds[DiscGod]).Set("extracted",kinds[DiscFolder]).Set("cso",kinds[DiscCso]).Set("conflicts",open);
    j.Set("canPush",CanPush).Set("push",o.push).Set("category",o.filter).Set("scan",o.scan).Set("skipInstalled",o.skipInstalled);
    j.Set("auroraScripts",o.auroraScripts).Set("followAddress",o.followAddress).Set("keepAwake",o.keepAwake).Set("webLan",o.webLan);
    j.Key("networks").Open('[');
    for(size_t i=0;i<networks.size();++i) j.String(networks[i]);
    j.Close(']');
#ifdef _WIN32
    j.Set("canFix",publicNetwork && InTray);
#else
    j.Set("canFix",false);
#endif
    j.Set("publicNetwork",publicNetwork);
    j.Key("warnings").Open('[');
    {
        std::lock_guard<std::mutex> hold(EventLock);
        int n=0;
        for(size_t i=Events.size();i-->0 && n<10;) if(Events[i].kind==EventWarning) { j.String(Scrubbed(config::ToUtf8(Events[i].text))); ++n; }
    }
    j.Close(']').Close('}');
    out.body=j.Text();
}

// The Health page ---------------------------------------------------------------

// What can keep a console from playing the PC's games, found as it is now:
// Aurora runs and answers FTP, DashLaunch's launch.ini loads NetDisc360.xex,
// the file there loads at 0x91C00000 (health::PluginBase), xbdm (where it's
// loaded) lists it among what runs, its NetDisc360.ini names this computer,
// NetISO.xex isn't in its way, and Nova's LiNK is off. Each finding is a
// check {id, tone (good, info, warn or bad), fix}: fix names what
// /api/health/fix can do about it ("" for nothing). The page words them.
struct HealthSeen { long long at; int bad, warn; };
std::mutex HealthLock;
std::map<DWORD,HealthSeen> Healths;           // The latest check of each console, under HealthLock.
std::map<DWORD,long long> HealthRestartedAt;  // When a fix restarted its Aurora (Now() ms), under HealthLock.
std::vector<unsigned char> PluginFile;        // NetDisc360.xex to put on consoles (server.rc, or --plugin); empty: none.
const char LinkOffDone[] = "link-off.txt";
const double HealthRestartQuietSeconds = 45;  // Nothing goes to a console while Aurora starts (COD hung once).

bool PluginFileGood() { return !PluginFile.empty() && health::XexBase(PluginFile.data(),PluginFile.size())==health::PluginBase; }
// The SHA-256 of that NetDisc360.xex, empty if there's none.
std::string BuiltInPluginSha() {
    static std::string sha=PluginFile.empty() ? std::string() : web::Sha256Hex(std::string(PluginFile.begin(),PluginFile.end()));
    return sha;
}

// A DashLaunch path for an FTP one: /Usb0/NetDisc360.xex is Usb:\NetDisc360.xex,
// /Hdd1/Plugins/NetDisc360.xex Hdd:\Plugins\NetDisc360.xex (see FtpPath).
std::string DashLaunchPath(const std::string& ftpPath) {
    size_t slash=ftpPath.find('/',1);
    std::string device=ftpPath.substr(1,slash==std::string::npos ? std::string::npos : slash-1), rest=slash==std::string::npos ? std::string() : ftpPath.substr(slash);
    std::string lower=Lower(device);
    if(lower=="usb0") device="Usb";
    else if(lower=="hdd1") device="Hdd";
    for(size_t i=0;i<rest.size();++i) if(rest[i]=='/') rest[i]='\\';
    return device+":"+rest;
}

// Whether the file at path is there, from its folder's listing (a read of a
// file that isn't there can stall FtpDll's next one); name gets its name as
// listed. listings keeps each folder's listing for the next.
bool ListedFile(FtpClient& ftp, const std::string& path, std::map<std::string,std::vector<FtpEntry> >& listings, std::string* name=NULL) {
    size_t cut=path.rfind('/');
    if(cut==std::string::npos) return false;
    std::string folder=cut ? path.substr(0,cut) : "/", file=path.substr(cut+1);
    std::string key=Lower(folder);
    if(!listings.count(key)) {
        std::vector<FtpEntry>& entries=listings[key];
        if(!ftp.Enters(folder.c_str()) || !ftp.List(folder.c_str(),entries)) entries.clear();
    }
    const std::vector<FtpEntry>& entries=listings[key];
    for(size_t i=0;i<entries.size();++i)
        if(!entries[i].folder && !_stricmp(entries[i].name.c_str(),file.c_str())) { if(name) *name=entries[i].name; return true; }
    return false;
}

// Where a NetDisc360.xex that launch.ini doesn't load may be on the console.
std::string PluginOnConsole(FtpClient& ftp, std::map<std::string,std::vector<FtpEntry> >& listings) {
    static const char* const places[]={"/Usb0/NetDisc360.xex","/Hdd1/Plugins/NetDisc360.xex","/Hdd1/NetDisc360.xex","/Usb0/Plugins/NetDisc360.xex"};
    for(size_t i=0;i<sizeof(places)/sizeof(places[0]);++i) if(ListedFile(ftp,places[i],listings)) return places[i];
    return std::string();
}

// The settings file the plugin in folder reads (see PluginServerOnConsole):
// the first NetDisc360.ini there or on the roots of Usb0: and Hdd1:, then
// NetIsoTiles.ini, its old name; "" when there's none.
std::string PluginIniOnConsole(FtpClient& ftp, const std::string& folder, std::map<std::string,std::vector<FtpEntry> >& listings) {
    static const char* const names[]={"NetDisc360.ini","NetIsoTiles.ini"};
    for(int n=0;n<2;++n) {
        const std::string places[]={folder+names[n],std::string("/Usb0/")+names[n],std::string("/Hdd1/")+names[n]};
        for(int i=0;i<3;++i) { std::string listed; if(ListedFile(ftp,places[i],listings,&listed)) return places[i].substr(0,places[i].rfind('/')+1)+listed; }
    }
    return std::string();
}

// Aurora's SystemSettings (settings.db, Name and Value): PluginLiNK is
// Nova's LiNK. False with why in error if it couldn't be read.
bool AuroraSystemSettings(FtpClient& ftp, const Options& o, std::map<std::string,std::string>& out, std::string& error) {
    out.clear();
    std::string folder=o.aurora+"/Data/Databases", name;
    std::map<std::string,std::vector<FtpEntry> > listings;
    if(!ListedFile(ftp,folder+"/settings.db",listings,&name)) { error="Aurora's settings.db isn't in "+folder+"."; return false; }
    std::vector<unsigned char> data;
    if(!ftp.Retrieve((folder+"/"+name).c_str(),data,64<<20)) { error=std::string("Couldn't read Aurora's settings.db: ")+ftp.Error(); return false; }
    std::vector<std::string> columns;
    columns.push_back("Name"); columns.push_back("Value");
    std::vector<std::vector<SqlValue> > rows;
    if(!ReadSqlTable(data,"SystemSettings",columns,rows,error)) { error="settings.db: "+error; return false; }
    for(size_t i=0;i<rows.size();++i)
        if(!rows[i][0].null) out[Lower(rows[i][0].text)]=rows[i][1].null ? std::string() : !rows[i][1].text.empty() ? rows[i][1].text : std::to_string(rows[i][1].number);
    return true;
}

// Whether a copy, title update or other job writes to the console now.
bool CopyingTo(DWORD address) {
    std::lock_guard<std::mutex> hold(CopyLock);
    for(size_t i=0;i<Copies.size();++i) if(Copies[i]->address==address && Copies[i]->state=="copying") return true;
    return false;
}

// FtpLockFor(address), waiting up to seconds for a push or save backup to finish.
bool LockFtp(DWORD address, double seconds) {
    std::mutex& m=FtpLockFor(address);
    for(double until=Now()+seconds;;Sleep(200)) {
        if(m.try_lock()) return true;
        if(Now()>=until) return false;
    }
}

bool RestartedLately(DWORD address) {
    std::lock_guard<std::mutex> hold(HealthLock);
    std::map<DWORD,long long>::const_iterator r=HealthRestartedAt.find(address);
    return r!=HealthRestartedAt.end() && Now()*1000-r->second<HealthRestartQuietSeconds*1000;
}

// The console's health as JSON (see HealthSeen), kept for the sidebar's count.
void HealthOf(DWORD address, web::Json& j) {
    Options o=Current();
    Console* known=ConsoleIfKnown(address);
    char text[16]; AddressText(address,text,sizeof(text));
    struct Check { std::string id, tone, fix; };
    std::vector<Check> checks;
    auto add=[&](const char* id, const char* tone, const char* fix) { Check c={id,tone,fix ? fix : ""}; checks.push_back(c); };
    bool playing=false, connected=known && known->connections>0;
    if(known) { std::lock_guard<std::mutex> hold(ConsoleLock); playing=connected && !known->mounted.empty() && !known->inAurora; }
    j.Open('{').Set("address",text).Set("at",(long long)time(NULL)).Set("known",known!=NULL).Set("connected",connected).Set("playing",playing)
     .Set("pluginFile",PluginFileGood());
    std::vector<std::string> addresses=PcAddresses();
    auto finish=[&]() {
        int bad=0, warn=0;
        j.Key("checks").Open('[');
        for(size_t i=0;i<checks.size();++i) {
            bad+=checks[i].tone=="bad"; warn+=checks[i].tone=="warn";
            j.Open('{').Set("id",checks[i].id).Set("tone",checks[i].tone).Set("fix",checks[i].fix).Close('}');
        }
        j.Close(']').Set("bad",bad).Set("warn",warn).Close('}');
        HealthSeen seen={(long long)time(NULL),bad,warn};
        std::lock_guard<std::mutex> hold(HealthLock);
        Healths[address]=seen;
    };
    if(RestartedLately(address)) { add("restarting","info",NULL); finish(); return; }
    // What runs on it, from xbdm: one question, answered at once.
    std::string answer, xbdmError;
    std::vector<health::Module> modules;
    bool xbdm=XbdmAnswer(address,o.xbdmPort,"modules",answer,xbdmError) && health::ParseModules(answer,modules);
    j.Set("xbdm",xbdm);
    const health::Module* taken=NULL;
    for(size_t i=0;i<modules.size() && !taken;++i)
        if(modules[i].base<=health::PluginBase && health::PluginBase-modules[i].base<modules[i].size && PluginKind(modules[i].name)!=std::string("tiles")) taken=&modules[i];
    if(taken) j.Key("taken").Open('{').Set("name",taken->name).Set("base",Hex8(taken->base)).Close('}');
    auto loadedAs=[&](const std::string& name) -> const health::Module* {
        for(size_t i=0;i<modules.size();++i) if(!_stricmp(modules[i].name.c_str(),name.c_str())) return &modules[i];
        return NULL;
    };
    FtpClient ftp(address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),8);
    bool greets=ftp.Greets();
    j.Set("ftp",greets);
    if(!greets) {
        // Aurora's FTP server doesn't run during a game.
        add(playing ? "in-game" : xbdm ? "no-aurora" : "offline",playing || !xbdm ? "info" : "bad",NULL);
        finish();
        return;
    }
    if(!LockFtp(address,20)) { add("busy","info",NULL); finish(); return; }
    std::lock_guard<std::mutex> ftpHold(FtpLockFor(address),std::adopt_lock);
    if(!ftp.Open()) { j.Set("loginError",std::string(ftp.Error())); add("login","bad",NULL); finish(); return; }
    std::map<std::string,std::vector<FtpEntry> > listings;
    LaunchIni ini;
    bool iniRead=ReadLaunchIni(ftp,ini,true);
    j.Set("launchIni",ini.path);
    if(!iniRead || ini.path.empty()) add("no-launch-ini","bad",NULL);
    const std::pair<int,std::string>* drive=NULL;
    const std::pair<int,std::string>* netiso=NULL;
    std::set<int> slots;
    for(size_t i=0;i<ini.plugins.size();++i) {
        slots.insert(ini.plugins[i].first);
        std::string path=FtpPath(ini.plugins[i].second);
        const char* kind=PluginKind(path.substr(path.rfind('/')+1));
        if(!drive && !strcmp(kind,"tiles")) drive=&ini.plugins[i];
        if(!netiso && !strcmp(kind,"netiso")) netiso=&ini.plugins[i];
    }
    int free=0;
    for(int s=1;s<=5 && !free;++s) if(!slots.count(s)) free=s;
    j.Set("freeSlot",free).Set("plugins",(int)ini.plugins.size());
    if(netiso) j.Key("netiso").Open('{').Set("slot",netiso->first).Set("path",netiso->second).Close('}');
    bool ownDrive=false;
    if(!ini.path.empty() && !drive) {
        std::string there=PluginOnConsole(ftp,listings);
        j.Set("pluginThere",there.empty() ? std::string() : DashLaunchPath(there));
        add("no-plugin","bad",free && (!there.empty() || PluginFileGood()) ? "plugin-add" : NULL);
        if(xbdm) {
            const health::Module* m=loadedAs("NetDisc360.xex");
            if(m) j.Key("loaded").Open('{').Set("name",m->name).Set("base",Hex8(m->base)).Close('}');
        }
    }
    if(drive) {
        std::string path=FtpPath(drive->second), name=path.substr(path.rfind('/')+1), folder=path.substr(0,path.rfind('/')+1);
        ownDrive=Lower(name).find("netdisc360")!=std::string::npos;
        j.Key("drive").Open('{').Set("slot",drive->first).Set("path",drive->second).Set("name",name).Set("own",ownDrive);
        std::vector<unsigned char> data;
        bool found=ListedFile(ftp,path,listings) && ftp.Retrieve(path.c_str(),data,16<<20);
        DWORD base=found ? health::XexBase(data.data(),data.size()) : 0;
        std::string sha=found ? web::Sha256Hex(std::string(data.begin(),data.end())) : std::string();
        bool compare=ownDrive && found && base==health::PluginBase && PluginFileGood();
        j.Set("found",found);
        if(found) j.Set("base",Hex8(base)).Set("size",(long long)data.size()).Set("sha256",sha);
        if(compare) j.Set("serverSha256",BuiltInPluginSha()).Set("sameAsServer",sha==BuiltInPluginSha());
        std::string from, server=found ? PluginServerOnConsole(ftp,folder,from) : std::string();
        // This computer: one of its addresses, or the one the console reaches it at.
        char reached[16]; AddressText(ftp.LocalAddress(),reached,sizeof(reached));
        bool here=!server.empty() && (server==reached || std::find(addresses.begin(),addresses.end(),server)!=addresses.end());
        if(found) j.Set("server",server).Set("serverFrom",from).Set("here",here);
        const health::Module* m=xbdm ? loadedAs(name) : NULL;
        if(m) j.Key("loaded").Open('{').Set("name",m->name).Set("base",Hex8(m->base)).Close('}');
        j.Close('}');
        if(!found) add("plugin-missing","bad",PluginFileGood() ? "plugin-put" : NULL);
        else if(base!=health::PluginBase) add("plugin-base","bad",PluginFileGood() ? "plugin-put" : NULL);
        else add("plugin-base","good",NULL);
        if(compare && sha!=BuiltInPluginSha()) add("plugin-different","warn","plugin-update");
        if(xbdm) add(m ? "loaded" : "not-loaded",m ? "good" : "bad",NULL);
        if(found) add(here ? "server" : "server-other",here ? "good" : ownDrive && !(netiso && netiso->first<drive->first) ? "bad" : "warn",here ? NULL : "server");
    }
    if(netiso && ownDrive) add(netiso->first<drive->first ? "netiso-first" : "netiso-after",netiso->first<drive->first ? "warn" : "bad","netiso-off");
    if(ini.plugins.size()>5) add("too-many","warn",NULL);
    if(drive || netiso) add(connected ? "connected" : "not-connected",connected ? "good" : "bad",NULL);
    // Nova's LiNK, and the script that turns it off once it ran.
    std::map<std::string,std::string> settings;
    std::string settingsError;
    std::string script=o.aurora+LinkOffScriptPath, done=XboxAppFolder(o)+"/"+LinkOffDone;
    bool pending=ListedFile(ftp,script,listings), ran=ListedFile(ftp,done,listings);
    if(ran) { ftp.Delete(script.c_str()); ftp.Delete(done.c_str()); pending=false; }
    if(AuroraSystemSettings(ftp,o,settings,settingsError)) {
        bool on=settings.count("pluginlink") && Trim(settings["pluginlink"])=="1";
        bool nova=!settings.count("pluginloadatboot") || Trim(settings["pluginloadatboot"])!="0";
        j.Set("link",on).Set("nova",nova);
        if(on && pending) add("link-pending","info",NULL);
        else if(on) add("link-on",nova ? "bad" : "warn","link-off");
        else add("link-off","good",NULL);
    } else { j.Set("linkError",settingsError); add("link-unknown","info",NULL); }
    ftp.Close();
    finish();
}

void HealthCheck(const web::Value& body, web::Reply& out) {
    std::string text;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { out.Error(400,"Send the console's IPv4 address, like 192.168.1.30."); return; }
    web::Json j;
    HealthOf(address,j);
    out.body=j.Text();
}

// For /api/state: the latest check of each console, and how many have a problem.
void HealthJson(web::Json& j) {
    std::lock_guard<std::mutex> hold(HealthLock);
    int problems=0;
    j.Key("health").Open('{').Key("consoles").Open('[');
    for(std::map<DWORD,HealthSeen>::const_iterator h=Healths.begin();h!=Healths.end();++h) {
        char text[16]; AddressText(h->first,text,sizeof(text));
        problems+=h->second.bad>0;
        j.Open('{').Set("address",text).Set("at",h->second.at).Set("bad",h->second.bad).Set("warn",h->second.warn).Close('}');
    }
    j.Close(']').Set("problems",problems).Close('}');
}

// Keeps a copy of a console's file on this computer before a fix changes it:
// console-backups\<address>\<name>-<time> next to the settings file; without
// one, next to the file on the console (<name>.netdisc-backup). False if it
// couldn't be kept.
bool KeepCopy(FtpClient& ftp, DWORD address, const std::string& path, const std::vector<unsigned char>& data, std::string& where) {
    Options o=Current();
    char text[16]; AddressText(address,text,sizeof(text));
    std::string name=path.substr(path.rfind('/')+1);
    if(!o.configPath.empty()) {
        char stamp[32]; time_t now=time(NULL); struct tm t;
#ifdef _WIN32
        const char slash='\\';
        bool known=!localtime_s(&t,&now);
#else
        const char slash='/';
        bool known=localtime_r(&now,&t)!=NULL;
#endif
        if(!known || !strftime(stamp,sizeof(stamp),"%Y%m%d-%H%M%S",&t)) _snprintf_s(stamp,sizeof(stamp),_TRUNCATE,"%lld",(long long)now);
        std::string folder=config::FolderOf(o.configPath)+"console-backups";
        config::MakeFolder(folder);
        folder+=slash+std::string(text);
        config::MakeFolder(folder);
        where=folder+slash+name+"-"+stamp;
        return config::WriteFile(where,std::string(data.begin(),data.end()),false);
    }
    where=path+".netdisc-backup";
    return ftp.Store(where.c_str(),data.data(),data.size());
}

bool StoreBytes(FtpClient& ftp, const std::string& path, const std::vector<unsigned char>& data) {
    return StoreChecked(ftp,path,std::string(data.begin(),data.end()));
}

// POST /api/health/fix {address, fix}: one of the checks' fixes (see
// HealthOf), made as the console is now, with a copy of each file it changes
// kept first. note: what was done and what's left (a restart, mostly).
bool HealthFix(const web::Value& body, std::string& note, std::string& error) {
    std::string text, fix;
    DWORD address;
    if(!Text(body,"address",text) || (address=inet_addr(text.c_str()))==INADDR_NONE || !address) { error="Send the console's IPv4 address, like 192.168.1.30."; return false; }
    Text(body,"fix",fix);
    static const std::set<std::string> fixes={"plugin-add","plugin-put","plugin-update","server","netiso-off","link-off"};
    if(!fixes.count(fix)) { error="Send fix plugin-add, plugin-put, plugin-update, server, netiso-off or link-off."; return false; }
    Options o=Current();
    Console* known=ConsoleIfKnown(address);
    if(known) {
        std::lock_guard<std::mutex> hold(ConsoleLock);
        if(known->connections>0 && !known->mounted.empty() && !known->inAurora) { error="It's in a game. Fix it once it's back in Aurora."; return false; }
    }
    if(CopyingTo(address)) { error="Something is being copied to it. Fix it once that's done."; return false; }
    if(RestartedLately(address)) { error="Aurora is starting again. Try in a minute."; return false; }
    if((fix=="plugin-put" || fix=="plugin-add") && !PluginFile.empty() && !PluginFileGood()) { error="The NetDisc360.xex this server has doesn't load at 0x91C00000 either."; return false; }
    if(!LockFtp(address,20)) { error="Its FTP server is busy with a push or a save backup. Try again in a minute."; return false; }
    std::lock_guard<std::mutex> ftpHold(FtpLockFor(address),std::adopt_lock);
    FtpClient ftp(address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),15);
    if(!ftp.Open()) { error=std::string("Aurora's FTP server: ")+ftp.Error()+"."; return false; }
    std::map<std::string,std::vector<FtpEntry> > listings;
    LaunchIni ini;
    if(!ReadLaunchIni(ftp,ini,true) || (fix!="link-off" && ini.path.empty())) { error="No launch.ini found on it."; return false; }
    const std::pair<int,std::string>* drive=NULL;
    const std::pair<int,std::string>* netiso=NULL;
    std::set<int> slots;
    for(size_t i=0;i<ini.plugins.size();++i) {
        slots.insert(ini.plugins[i].first);
        std::string path=FtpPath(ini.plugins[i].second);
        const char* kind=PluginKind(path.substr(path.rfind('/')+1));
        if(!drive && !strcmp(kind,"tiles")) drive=&ini.plugins[i];
        if(!netiso && !strcmp(kind,"netiso")) netiso=&ini.plugins[i];
    }
    std::vector<unsigned char> iniData, old;
    std::string kept;
    auto readIni=[&]() -> bool { if(!ftp.Retrieve(ini.path.c_str(),iniData,256<<10)) { error=std::string("Couldn't read ")+ini.path+": "+ftp.Error(); return false; } return true; };
    auto keep=[&](const std::string& path, const std::vector<unsigned char>& data) -> bool {
        if(KeepCopy(ftp,address,path,data,kept)) { Log("Xbox %s: kept a copy of %s in %s before the Health page's fix.",text.c_str(),path.c_str(),config::FromUtf8(kept).c_str()); return true; }
        error="Couldn't keep a copy of "+path+" first, so it wasn't changed.";
        return false;
    };
    // NetDisc360.ini next to the plugin in folder names this computer (the
    // address the console reaches it at): the one the plugin reads changed,
    // else a new one there.
    char here[16]; AddressText(ftp.LocalAddress(),here,sizeof(here));
    auto pointHere=[&](const std::string& folder, std::string& changed) -> bool {
        std::string path=PluginIniOnConsole(ftp,folder,listings);
        std::vector<unsigned char> data;
        if(!path.empty()) {
            if(!ftp.Retrieve(path.c_str(),data,64<<10)) { error="Couldn't read "+path+": "+ftp.Error(); return false; }
            if(!keep(path,data)) return false;
        } else path=folder+"NetDisc360.ini";
        std::string fixed=health::SetServer(std::string(data.begin(),data.end()),here);
        if(!StoreChecked(ftp,path,fixed)) { error="Couldn't write "+path+": "+ftp.Error(); return false; }
        changed=path;
        return true;
    };
    const std::string restart=" Restart the Xbox: DashLaunch loads its plugins, and they read their settings, as it starts.";
    if(fix=="plugin-add") {
        if(drive) { error="launch.ini loads "+drive->second+" already."; return false; }
        int free=0;
        for(int s=1;s<=5 && !free;++s) if(!slots.count(s)) free=s;
        if(!free) { error="launch.ini has 5 plugins, the most DashLaunch loads. Take one out first."; return false; }
        std::string target=PluginOnConsole(ftp,listings);
        bool put=target.empty();
        if(put) {
            if(!PluginFileGood()) { error="There's no NetDisc360.xex on the console, and this server has none built in to put there."; return false; }
            // Next to launch.ini: on the USB stick for ABadAvatar consoles, Hdd1:\Plugins on RGH ones.
            target=!Lower(ini.path).compare(0,5,"/hdd1") ? "/Hdd1/Plugins/NetDisc360.xex" : ini.path.substr(0,ini.path.rfind('/')+1)+"NetDisc360.xex";
            EnsureFolder(ftp,target.substr(0,target.rfind('/')));
            if(!StoreBytes(ftp,target,PluginFile)) { error="Couldn't write "+target+": "+ftp.Error(); return false; }
        }
        std::string server;
        if(!pointHere(target.substr(0,target.rfind('/')+1),server)) return false;
        if(!readIni() || !keep(ini.path,iniData)) return false;
        std::string line=DashLaunchPath(target);
        if(!StoreChecked(ftp,ini.path,health::SetPlugin(std::string(iniData.begin(),iniData.end()),free,line))) { error="Couldn't write "+ini.path+": "+ftp.Error(); return false; }
        note=(put ? "Put NetDisc360.xex in "+line+" and added" : "Added "+line)+" to launch.ini as plugin "+std::to_string(free)+", and "+server+" names this computer ("+here+")."+restart;
    }
    else if(fix=="plugin-put" || fix=="plugin-update") {
        if(!drive) { error="launch.ini loads no NetDisc360.xex."; return false; }
        if(!PluginFileGood()) { error="This server has no NetDisc360.xex built in to put there. Get it from NetDisc360's release on GitHub."; return false; }
        std::string path=FtpPath(drive->second);
        // The console or the server may have changed since Health checked it.
        // Only replace the exact pair of files the user confirmed.
        if(fix=="plugin-update" || ListedFile(ftp,path,listings)) {
            if(!ftp.Retrieve(path.c_str(),old,16<<20)) { error="Couldn't read "+path+" for backup. Check the console again."; return false; }
            if(fix=="plugin-update") {
                std::string before, after;
                if(!Text(body,"sha256",before) || !Text(body,"serverSha256",after) ||
                   before!=web::Sha256Hex(std::string(old.begin(),old.end())) || after!=BuiltInPluginSha() ||
                   before==after || Lower(path.substr(path.rfind('/')+1)).find("netdisc360")==std::string::npos) {
                    error="The plugin changed. Check the console again before updating.";
                    return false;
                }
            }
            if(!keep(path,old)) return false;
        }
        EnsureFolder(ftp,path.substr(0,path.rfind('/')));
        if(!StoreBytes(ftp,path,PluginFile)) {
            error="Couldn't write and verify "+path+".";
            if(!old.empty()) error+=StoreBytes(ftp,path,old) ? " Restored the previous plugin." : " Restore the backup at "+kept+" before restarting the Xbox.";
            return false;
        }
        note="Put this server's NetDisc360.xex (at 0x91C00000) in "+drive->second+"."+restart;
    }
    else if(fix=="server") {
        if(!drive) { error="launch.ini loads no NetDisc360.xex."; return false; }
        std::string path=FtpPath(drive->second), changed;
        if(!pointHere(path.substr(0,path.rfind('/')+1),changed)) return false;
        note=DashLaunchPath(changed)+" names this computer ("+std::string(here)+") now."+restart;
    }
    else if(fix=="netiso-off") {
        if(!netiso) { error="launch.ini doesn't load NetISO.xex."; return false; }
        if(!drive || Lower(drive->second).find("netdisc360")==std::string::npos) { error="NetISO.xex is the disc drive here: launch.ini has no NetDisc360.xex to take over."; return false; }
        if(!readIni() || !keep(ini.path,iniData)) return false;
        if(!StoreChecked(ftp,ini.path,health::CommentPlugin(std::string(iniData.begin(),iniData.end()),netiso->first))) { error="Couldn't write "+ini.path+": "+ftp.Error(); return false; }
        note="Took "+netiso->second+" out of launch.ini (its line is still there, with ; in front), so NetDisc360.xex is the disc drive."+restart;
    }
    else {
        std::string script=o.aurora+LinkOffScriptPath, done=XboxAppFolder(o)+"/"+LinkOffDone;
        std::map<std::string,std::string> settings;
        std::string why;
        if(!AuroraSystemSettings(ftp,o,settings,why)) { error=why; return false; }
        if(Trim(settings["pluginlink"])!="1") { error="LiNK is off in Aurora's settings already."; return false; }
        std::vector<unsigned char> db;
        std::string dbPath=o.aurora+"/Data/Databases/settings.db";
        if(!ftp.Retrieve(dbPath.c_str(),db,64<<20) || !keep(dbPath,db)) { if(error.empty()) error="Couldn't read "+dbPath+" to keep a copy."; return false; }
        EnsureFolders(ftp,XboxAppFolder(o));
        if(ListedFile(ftp,done,listings)) ftp.Delete(done.c_str());
        for(size_t at=1;(at=std::string(LinkOffScriptPath).find('/',at))!=std::string::npos;++at) EnsureFolder(ftp,o.aurora+std::string(LinkOffScriptPath).substr(0,at));
        if(!StoreChecked(ftp,script,LinkOffScript(done))) { error="Couldn't write "+script+": "+ftp.Error(); return false; }
        Log("Xbox %s: wrote %s, so Aurora turns LiNK off as it starts.",text.c_str(),script.c_str());
        ftp.Close();
        AuroraWeb aurora(address,o.auroraWebPort,o.auroraWebUser,o.auroraWebPassword,5);
        if(o.restartAurora && aurora.RestartAurora()) {
            { std::lock_guard<std::mutex> hold(HealthLock); HealthRestartedAt[address]=(long long)(Now()*1000); }
            Log("Xbox %s: restarted Aurora so it turns LiNK off.",text.c_str());
            note="Aurora restarts now and turns LiNK off as it starts. Then restart the Xbox, so Nova starts without it.";
        } else note="Aurora turns LiNK off the next time it starts. Restart Aurora, then the Xbox, so Nova starts without it.";
        return true;
    }
    Log("Xbox %s: %s",text.c_str(),note.c_str());
    return true;
}

// Catches a console whose Aurora runs (it answers pings on its FTP port) but
// whose plugin hasn't connected for HealthQuietSeconds: it gets a check, and
// when that finds a problem, an event and (in the notification area) a
// message, once until its plugin connects again.
const double HealthQuietSeconds = 120;
void HealthLoop() {
    std::map<DWORD,long long> quietSince, told;
    for(;;) {
        Sleep(5000);
        Options o=Current();
        std::vector<Console*> consoles=AllConsoles();
        long long now=(long long)(Now()*1000);
        for(size_t i=0;i<consoles.size();++i) {
            Console& c=*consoles[i];
            if(c.connections>0 || !c.answers || c.offline || o.pingSeconds<=0) { quietSince.erase(c.address); told.erase(c.address); continue; }
            long long& since=quietSince[c.address];
            if(!since) since=now;
            if(now-since<HealthQuietSeconds*1000 || told.count(c.address) || CopyingTo(c.address) || RestartedLately(c.address)) continue;
            told[c.address]=now;
            web::Json j;
            HealthOf(c.address,j);
            int bad;
            { std::lock_guard<std::mutex> hold(HealthLock); bad=Healths[c.address].bad; }
            if(!bad) continue;
            XboxLog(c,"Aurora runs, but its plugin hasn't connected for %.0f s; the Health page lists %s.",HealthQuietSeconds,Count(bad,"problem","problems").c_str());
            XboxEvent(c,EventWarning,"Aurora runs, but NetDisc360.xex isn't connected: see Health",std::string(c.text)+": Aurora runs, but NetDisc360.xex isn't connected");
#ifdef _WIN32
            if(InTray) Notify("Check "+std::string(c.text),"Aurora runs there, but NetDisc360.xex isn't connected. The Health page says why and can fix it.","#health");
#endif
        }
    }
}

void Api(const web::Request& r, web::Reply& out) {
    web::Value body;
    if(r.method=="POST" && !web::Parse(r.body,body)) { out.Error(400,"That isn't JSON."); return; }
    std::string error;
    if(r.method=="GET" && r.path=="/api/state") State(out);
    else if(r.method=="GET" && r.path=="/api/games") Games(out);
    else if(r.method=="GET" && r.path=="/api/log") LogSince(atoll(r.Param("after").c_str()),out);
    else if(r.method=="GET" && r.path=="/api/system") FactsJson(out);
    else if(r.method=="GET" && r.path=="/api/compress") CompressState(r.Param("fresh")=="1",out);
    else if(r.method=="GET" && r.path=="/api/tasks") TasksState(out);
    else if(r.method=="POST" && r.path=="/api/compress") {
        if(!StartCompress(body,error)) out.Error(400,error);
        else CompressState(false,out);
    } else if(r.method=="POST" && r.path=="/api/compress/stop") { StopCompress(body); CompressState(false,out); }
    else if(r.method=="POST" && r.path=="/api/compress/remove") {
        std::string said, error;
        if(!RemoveOriginal(body,said,error)) out.Error(400,error);
        else { web::Json j; j.Open('{').Set("ok",true).Set("said",config::ToUtf8(said)).Close('}'); out.body=j.Text(); }
    }
    else if(r.method=="GET" && r.path=="/api/browse") Browse(r.Param("path"),out);
    else if(r.method=="POST" && r.path=="/api/consoles/find") FindConsoles(body,out);
    else if(r.method=="POST" && r.path=="/api/consoles/check") CheckConsole(body,out);
    else if(r.method=="POST" && r.path=="/api/health/check") HealthCheck(body,out);
    else if(r.method=="POST" && r.path=="/api/health/fix") {
        std::string note;
        if(HealthFix(body,note,error)) { web::Json j; j.Open('{').Set("ok",true).Set("note",note).Close('}'); out.body=j.Text(); }
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/install") {
        if(StartCopy(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/copy") {
        if(StartGameCopy(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/consoles/tiles") {
        if(SetTileChoice(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/console/remove") {
        if(StartRemove(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(!r.path.compare(0,17,"/api/titleupdates") && r.path!="/api/titleupdates/all" && r.path!="/api/titleupdates/compare" && Current().tuFolder.empty()) {
        out.Error(409,TuNoFolder);  // Nothing of title updates before their folder is chosen.
    } else if(r.method=="GET" && r.path=="/api/titleupdates") TitleUpdates(r.Param("game"),r.Param("refresh")=="1",out);
    else if(r.method=="GET" && r.path=="/api/titleupdates/all") AllTitleUpdates(out);
    else if(r.method=="POST" && r.path=="/api/titleupdates/install") {
        int queued=0;
        if(InstallTitleUpdates(body,error,queued)) out.body="{\"ok\":true,\"queued\":"+std::to_string(queued)+"}";
        else out.Error(400,error);
    } else if(r.method=="POST" && (r.path=="/api/titleupdates/use" || r.path=="/api/titleupdates/off")) {
        if(SwitchTitleUpdate(body,r.path=="/api/titleupdates/off",error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/titleupdates/scan") {
        const web::Value* force=body.Get("force");
        if(StartTuScan(error,force && force->type==web::Value::Bool && force->boolean)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/titleupdates/check") {
        std::string address;
        Text(body,"address",address);
        DWORD at=INADDR_NONE;
        if(CopyTarget(address,at,error) && QueueTuCheck(at,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/install/stop") {
        if(StopCopy(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="GET" && r.path=="/api/setup") SetupCheck(out);
    else if(r.method=="GET" && r.path=="/api/console/status") ConsoleStatus(r.Param("address"),out);
    else if(r.method=="GET" && r.path=="/api/console/gamelog") GameLog(r.Param("address"),r.Param("game"),out);
    else if((r.method=="GET" && (r.path=="/api/console/screenshots" || r.path=="/api/console/screenshot")) ||
            (r.method=="POST" && (r.path=="/api/console/screenshot/take" || r.path=="/api/console/screenshot/delete"))) Screenshots(r,body,out);
    else if(r.method=="POST" && r.path=="/api/console/power") {
        if(Power(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="GET" && r.path=="/api/console/setup") ConsoleSetup(r.Param("address"),NULL,out);
    else if(r.method=="POST" && r.path=="/api/console/setup") { std::string address; Text(body,"address",address); ConsoleSetup(address,&body,out); }
    else if(r.method=="POST" && r.path=="/api/console/setup/restore") {
        std::string backup;
        if(RestoreLaunchIni(body,backup,error)) { web::Json j; out.body=j.Open('{').Set("ok",true).Set("backup",backup).Close('}').Text(); }
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/console/identify") {
        if(Identify(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/play") {
        if(Play(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/party") {
        if(ChangeParty(body,error)) { out.body="{\"ok\":true}"; MakeProfilesSoon(AutoMakeDelaySeconds); }
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/party/raffle") PartyRaffle(body,out);
    else if(r.method=="POST" && r.path=="/api/party/presets") PartyPresetsChange(body,out);
    else if(r.method=="POST" && r.path=="/api/party/stats") RefreshGuestStats(out);
    else if(r.method=="POST" && r.path=="/api/party/open") {
        int opened=0;
        if(!OpenPartyEverywhere("",opened,error)) out.Error(400,error);
        else { web::Json j; j.Open('{').Set("ok",true).Set("opened",opened).Close('}'); out.body=j.Text(); }
    }
    else if(r.method=="POST" && r.path=="/api/party/spin") PartySpin(body,out);
    else if(r.method=="POST" && r.path=="/api/party/keep") {
        int round;
        if(!KeepTeams(round,error)) out.Error(400,error);
        else { web::Json j; j.Open('{').Set("ok",true).Set("round",round).Close('}'); out.body=j.Text(); }
    }
    else if(r.method=="POST" && r.path=="/api/party/seats") {
        if(ChangeSeats(body,error)) { out.body="{\"ok\":true}"; PushSeatProfilesSoon(); }
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/party/start") PartyStart(body,out);
    else if(r.method=="POST" && r.path=="/api/party/winner") PartyWinner(body,out);
    else if(r.method=="POST" && r.path=="/api/party/vote") PartyVote(body,out);
    else if(r.method=="POST" && r.path=="/api/party/power") PartyPower(body,out);
    else if(r.method=="POST" && r.path=="/api/party/asset") PartyAsset(body,out);
    else if(r.method=="POST" && r.path=="/api/party/asset/remove") {
        if(RemovePartyAsset(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="GET" && r.path=="/api/party/asset") PartyAssetFile(r,out);
    else if(r.method=="GET" && r.path=="/api/party/profiles") GuestProfilesJson(out);
    else if(r.method=="GET" && r.path=="/api/users") UsersJson(out);
    else if(r.method=="POST" && r.path=="/api/users") UsersChange(body,out);
    else if(r.method=="POST" && r.path=="/api/users/profiles") UserProfilesChange(body,out);
    else if(r.method=="GET" && r.path=="/api/party/profiles/picture") GuestPictureFile(r,out);
    else if(r.method=="POST" && r.path=="/api/party/profiles") GuestProfilesChange(body,out);
    else if(r.method=="GET" && r.path=="/api/systemlink") SystemLinkList(out);
    else if(r.method=="GET" && r.path=="/api/titleupdates/compare") TitleUpdatesList(out);
    else if(r.method=="POST" && r.path=="/api/network/private") {
#ifdef _WIN32
        if(!InTray) out.Error(400,"Only NetDisc360.exe in the notification area can change the network.");
        else {
            // Windows' prompt waits for an answer on this computer.
            std::thread([]() {
                std::string why;
                if(MakeNetworksPrivate(why)) Log("Windows was asked to make the Public network(s) Private (the administrator prompt was answered).");
                else Log("The network wasn't changed: %s",why.c_str());
            }).detach();
            Log("Asking Windows to make the network Private; answer its prompt on this computer.");
            out.body="{\"ok\":true}";
        }
#else
        out.Error(400,"Only Windows has network categories.");
#endif
    }
    else if(r.method=="POST" && r.path=="/api/consoles/art") ConsoleArt(body,out);
    else if(r.method=="POST" && r.path=="/api/consoles/speed") SpeedTest(body,out);
    else if(r.method=="GET" && r.path=="/api/metrics") Metrics(out);
    else if(r.method=="POST" && r.path=="/api/consoles/add") {
        if(AddConsole(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    }
    else if(r.method=="POST" && r.path=="/api/settings") {
        if(ChangeSettings(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/conflict") {
        if(ChooseCopy(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/password") {
        std::string password;
        if(PasswordFixed) out.Error(400,"The password is set with NETDISC_WEB_PASSWORD, so it's changed there.");
        else if(!Text(body,"password",password)) out.Error(400,"Send the new password.");
        else if(password.empty() && Current().webLan) out.Error(400,"Turn off \"Other devices can open it\" first; without a password anyone on the network could change your settings.");
        else {
            web::SetPasswordHash(web::HashPassword(password));
            Log(password.empty() ? "The dashboard's password was removed." : "The dashboard's password was changed.");
            Save();
            out.body="{\"ok\":true}";
        }
    } else if(r.method=="GET" && r.path=="/api/backups") Backups(out);
    else if(r.method=="POST" && r.path=="/api/backup") {
        std::string name;
        if(!MakeBackup("manual",name,error)) out.Error(400,error);
        else { web::Json j; j.Open('{').Set("ok",true).Set("name",name).Close('}'); out.body=j.Text(); }
    } else if(r.method=="GET" && r.path=="/api/backup") {
        std::string name=r.Param("name");
        if(!ReadBackup(name,out.body,error)) out.Error(404,error);
        else { out.type="application/zip"; out.download=name; }
    } else if(r.method=="POST" && r.path=="/api/backup/delete") {
        std::string name, data;
        Text(body,"name",name);
        if(!ReadBackup(name,data,error)) out.Error(404,error);
        else {
            bool removed;
            { std::lock_guard<std::mutex> hold(BackupLock); removed=config::RemoveFile(BackupPath(name)); }
            if(!removed) out.Error(400,"That backup couldn't be deleted.");
            else { Log("Deleted the backup %s.",name.c_str()); out.body="{\"ok\":true}"; }
        }
    } else if(r.method=="POST" && r.path=="/api/restore") {
        // A backup in the folder by name, or a file from the browser (base64).
        std::string name, file, data;
        std::vector<std::string> notes;
        bool ok;
        if(Text(body,"name",name)) ok=ReadBackup(name,data,error);
        else if(Text(body,"file",file)) {
            ok=backup::FromBase64(file,data) && !data.empty();
            if(!ok) error="That file didn't arrive whole; try again.";
        } else { ok=false; error="Send a backup's name, or a file."; }
        if(ok && Restore(data,notes,error,name)) {
            web::Json j;
            j.Open('{').Set("ok",true).Key("notes").Open('[');
            for(size_t i=0;i<notes.size();++i) j.String(notes[i]);
            j.Close(']').Close('}');
            out.body=j.Text();
        } else out.Error(400,error);
    } else if(r.method=="GET" && r.path=="/api/saves") SaveList(out);
    else if(r.method=="GET" && r.path=="/api/save") {
        std::string name=r.Param("name");
        Options o=Current();
        if(SavesFolder(o).empty() || !saves::Named(name) || !config::ReadFile(SavePath(o,name),out.body,300<<20)) out.Error(404,"That save backup isn't there any more.");
        else { out.type="application/zip"; out.download=name; }
    } else if(r.method=="POST" && r.path=="/api/saves/backup") {
        if(!SaveAll(body,out,error)) out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/saves/conflict") {
        if(ResolveConflict(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/saves/restore") {
        if(RestoreSaves(body,error)) out.body="{\"ok\":true}";
        else out.Error(400,error);
    } else if(r.method=="POST" && r.path=="/api/saves/delete") {
        std::string name;
        Text(body,"name",name);
        Options o=Current();
        std::string needed=ConflictNeeds(name);
        if(!needed.empty()) out.Error(400,needed);
        else if(SavesFolder(o).empty() || !saves::Named(name) || !config::RemoveFile(SavePath(o,name))) out.Error(404,"That save backup isn't there any more.");
        else { Log("Deleted the save backup %s.",name.c_str()); out.body="{\"ok\":true}"; }
    } else if(r.method=="POST" && !r.path.compare(0,10,"/api/sync/")) SyncApi(r.path.substr(10),body,out);
    else if(r.path=="/api/stats" || !r.path.compare(0,11,"/api/stats/")) StatsApi(r.method,r.path.size()>11 ? r.path.substr(11) : std::string(),body,out);
    else if(r.method=="GET" && r.path=="/api/update") UpdateInfo(out);
    else if(r.method=="POST" && r.path=="/api/update/check") {
        if(!ChecksUpdates(Current())) out.Error(400,"The dashboard checks for updates itself here.");
        else { CheckForUpdate(error); UpdateInfo(out); }
    } else if(r.method=="POST" && r.path=="/api/update/install") {
        std::string wanted;
        Text(body,"version",wanted);
        if(StartInstall(error,false,wanted)) out.body="{\"ok\":true}";
        else out.Error(400,error);
#ifdef _WIN32
    } else if(r.method=="POST" && r.path=="/api/restart" && InTray) {
        bool installing;
        { std::lock_guard<std::mutex> hold(UpdateLock); installing=Updates.installing; }
        if(installing) out.Error(400,"It's installing an update, which restarts it.");
        else {
            Log("Restarting (asked on the dashboard).");
            if(Restart(error)) out.body="{\"ok\":true}";
            else out.Error(400,error);
        }
#endif
    } else if(r.method=="POST" && r.path=="/api/forget") {
        std::string address;
        Text(body,"address",address);
        {
            std::lock_guard<std::mutex> hold(ConsoleLock);
            std::lock_guard<std::mutex> settings(SettingsLock);
            for(size_t i=0;i<Known.size();++i) if(Known[i].address==address) Known.erase(Known.begin()+long(i--));
            for(auto c:Consoles) if(address==c->text) {
                c->hiddenAt=c->seenAt;
                if(!c->connections) { c->identity=consoleid::Identity(); c->nameAt=0; }
            }
        }
        Save();
        out.body="{\"ok\":true}";
    } else out.Error(404,"There's no "+r.method+" "+r.path+".");
}

std::mutex WebLock;
std::string DashboardUrl;

void StartWeb(const Options& o, bool announce) {
    if(o.webPort<=0) return;
    std::lock_guard<std::mutex> hold(WebLock);
    std::string address=WebAddress(o), error;
    char url[64];
    if(!web::Start(address,o.webPort,Api,error)) {
        Log("The dashboard %s: %s",announce ? "stays where it was" : "isn't available",error.c_str());
#ifdef _WIN32
        if(InTray && !announce) DashboardReady("",error);
#endif
        return;
    }
    _snprintf_s(url,sizeof(url),_TRUNCATE,"http://127.0.0.1:%d/",o.webPort);
    DashboardUrl=url;
    std::vector<std::string> addresses=PcAddresses();
    if(address=="0.0.0.0" && !addresses.empty()) {
        std::string others;
        for(size_t i=0;i<addresses.size();++i) others+=(i ? ", http://" : "http://")+addresses[i]+":"+Number(o.webPort)+"/";
        Log("Dashboard: %s (from other devices too: %s)",url,others.c_str());
    } else if(address=="0.0.0.0") Log("Dashboard: port %d on this computer's address.",o.webPort);
    else Log("Dashboard: %s (on this computer).",url);
#ifdef _WIN32
    if(InTray && !announce) DashboardReady(url,"");
#endif
}

// Start-up ---------------------------------------------------------------

bool LoadFile(const std::string& path, std::vector<unsigned char>& out) {
    FILE* f=fopen(path.c_str(),"rb"); if(!f) return false;
    out.clear(); unsigned char part[65536]; size_t got;
    while((got=fread(part,1,sizeof(part),f))>0) out.insert(out.end(),part,part+got);
    fclose(f);
    return !out.empty();
}

bool BuiltIn(int id, std::vector<unsigned char>& out) {
#ifdef _WIN32
    HRSRC found=FindResourceA(NULL,MAKEINTRESOURCEA(id),MAKEINTRESOURCEA(10) /* RT_RCDATA */);
    HGLOBAL loaded=found ? ::LoadResource(NULL,found) : NULL;
    const unsigned char* data=loaded ? static_cast<const unsigned char*>(LockResource(loaded)) : NULL;
    if(!data) return false;
    out.assign(data,data+SizeofResource(NULL,found));
    return true;
#else
    (void)id; (void)out;
    return false;
#endif
}

void Usage() {
    printf(
        "NetDisc360, a NetISO server for Aurora. Serves the games in folders and their\n"
        "subfolders to the NetISO plugin, and keeps the Xbox's game folders for Aurora in\n"
        "step with them. Its dashboard is a web page: http://127.0.0.1:8360 by default.\n"
        "Games can be ISOs, extracted to a folder (default.xex at the top; a \"Disc 2\"\n"
        "folder inside is a disc of its own), or Games on Demand packages. An original\n"
        "Xbox game (default.xbe at the top) is served too. Each game is served once;\n"
        "extra copies are listed so they can be removed.\n\n"
        "  netdisc [options] [folder ...]   (default: the current folder)\n\n"
        "  --config <file>         keep the settings in this file, and take them from it:\n"
        "                          what the dashboard changes is kept there and wins over\n"
        "                          these options\n"
        "  --xbox <address>        a console to update; give it once for each (default: every\n"
        "                          console that connects)\n"
        "  --ftp-user <name>       Aurora's FTP login (xboxftp)\n"
        "  --ftp-password <text>   (xboxftp; or set NETDISC_FTP_PASSWORD)\n"
        "  --xbox-folder <path>    the game folder on the Xbox, as an FTP path (/Hdd1/NetDisc360/Games)\n"
        "  --aurora <path>         Aurora's folder on the Xbox, as an FTP path (/Hdd1/Apps/Aurora)\n"
        "  --no-push               only serve games; leave the Xbox alone\n"
        "  --no-category           leave Aurora's Xbox 360 category alone\n"
        "  --no-scan               don't ask Aurora to scan after adding or removing games\n"
        "  --no-auto-profiles      don't make a LAN party guest's profile by itself once\n"
        "                          the name is on the list (Make profiles on the page does)\n"
        "  --installed <folders>   where games installed on the Xbox are, as FTP paths with\n"
        "                          semicolons between (/Hdd1/Games); those and Games on Demand\n"
        "                          get no game folder\n"
        "  --no-installed          give games installed on the Xbox a game folder too\n"
        "  --no-aurora-scripts     no cleanup script or \"PC is off\" filter in Aurora\n"
        "  --aurora-web-port <n>   Aurora's web server, to start games and restart Aurora (9999)\n"
        "  --xbdm-port <n>         The consoles' debug monitor, to turn them off (730)\n"
        "  --online-wait <s>       after the Xbox's FTP comes back, the longest wait for the Xbox\n"
        "                          to come online before writing game folders (120)\n"
        "  --remove-wait <s>       how long after the start (or a change of game folders) game\n"
        "                          folders whose game is gone are kept on the Xbox (60)\n"
        "  --installed-every <s>   how often each console's installed games are looked at again (300);\n"
        "                          0: only when Aurora starts or a game ends\n"
        "  --ping <s>              how often each console is pinged to see it's still on (30);\n"
        "                          0: never\n"
        "  --port <n>              NetISO port (4323)   --ftp-port <n>  (21)\n"
        "  --web-port <n>          the dashboard's port (8360); 0: no dashboard\n"
        "  --web-bind <address>    where the dashboard listens: 127.0.0.1, this computer only\n"
        "                          (default), or 0.0.0.0, the network too. A password for it\n"
        "                          is set on the dashboard or with NETDISC_WEB_PASSWORD.\n"
        "  --compress <file> ...   compress ISOs (or the ISOs in .7z and .zip archives) into\n"
        "                          CSO files next to them, which are served like ISOs, and\n"
        "                          stop; --whole before them keeps the space no file uses\n"
        "  -v                      log every request\n"
        "  -r, -b                  accepted for netiso-srv's command line; subfolders are always searched\n");
}

// fromFile: the settings file's "options" (see LoadConfig), which may come
// from a backup: there, nothing that ends the program, opens the dashboard to
// the network or picks the files it runs or sends to the Xbox.
bool ParseArguments(const std::vector<std::string>& args, Options& o, bool fromFile) {
    for(size_t i=0;i<args.size();++i) {
        const std::string& a=args[i];
        bool hasValue=i+1<args.size();
        if(fromFile && (a=="-h" || a=="--help" || a=="/?" || a=="--push-once" || a=="--config" || a=="--releases" ||
                        a=="--stats-url" || a=="--web-bind" || a=="--launcher" || a=="--boot")) return false;
        if(a=="-h" || a=="--help" || a=="/?") { Usage(); exit(0); }
        else if(a=="-r" || a=="-b") {}
        else if(a=="-v") o.verbose=true;
        else if(a=="--no-push") o.push=false;
        else if(a=="--push") o.push=true;  // After --no-push (the tests' dashboard servers).
        else if(a=="--no-category") o.filter=false;
        else if(a=="--no-scan") o.scan=false;
        else if(a=="--no-auto-profiles") o.autoProfiles=false;
        else if(a=="--no-installed") o.skipInstalled=false;
        else if(a=="--no-aurora-scripts") o.auroraScripts=false;
        else if(a=="--tidy-aurora") o.tidyAurora=true;  // For the tests.
        else if(a=="--push-once") o.pushOnce=true;  // For the tests.
        else if(hasValue && a=="--xbox") {
            DWORD xbox=inet_addr(args[++i].c_str());
            if(xbox==INADDR_NONE || !xbox) { fprintf(stderr,"--xbox needs an IPv4 address like 192.168.1.20.\n"); return false; }
            if(std::find(o.xboxes.begin(),o.xboxes.end(),xbox)==o.xboxes.end()) o.xboxes.push_back(xbox);
        }
        else if(hasValue && a=="--ftp-user") o.ftpUser=args[++i];
        else if(hasValue && a=="--ftp-password") o.ftpPassword=args[++i];
        else if(hasValue && a=="--xbox-folder") o.xboxFolder=args[++i];
        else if(hasValue && a=="--aurora") o.aurora=args[++i];
        else if(hasValue && a=="--installed") o.installedFolders=args[++i];
        else if(hasValue && a=="--aurora-web-port") o.auroraWebPort=atoi(args[++i].c_str());
        else if(hasValue && a=="--live-every") LiveEverySeconds=std::max(1.0,atof(args[++i].c_str()));  // For the tests.
        else if(hasValue && a=="--xbdm-port") o.xbdmPort=atoi(args[++i].c_str());
        else if(hasValue && a=="--name-port") o.namePort=atoi(args[++i].c_str());  // For the tests.
        else if(hasValue && a=="--xboxunity") o.xboxUnity=args[++i];
        else if(hasValue && a=="--tu-folder") o.tuFolder=args[++i];
        else if(hasValue && a=="--stats-url") o.statsUrl=args[++i];  // For the tests ("" for none).
        else if(hasValue && a=="--stats-delay") StatsDelay=std::max(0.0,atof(args[++i].c_str()));  // For the tests.
        else if(hasValue && a=="--xbox-images") o.xboxImages=args[++i];
        else if(hasValue && a=="--lookup-seconds") tu::LookupSeconds=std::max(1,atoi(args[++i].c_str()));  // For the tests.
        else if(hasValue && a=="--port") o.port=atoi(args[++i].c_str());
        else if(hasValue && a=="--ftp-port") o.ftpPort=atoi(args[++i].c_str());
        else if(hasValue && a=="--launcher") o.launcherPath=args[++i];
        else if(hasValue && a=="--boot") o.bootPath=args[++i];
        else if(hasValue && a=="--plugin") o.pluginPath=args[++i];
        else if(hasValue && a=="--online-wait") o.onlineWait=atof(args[++i].c_str());
        else if(hasValue && a=="--remove-wait") o.removeWait=atof(args[++i].c_str());
        else if(hasValue && a=="--installed-every") o.installedEvery=atof(args[++i].c_str());
        else if(hasValue && a=="--ping") o.pingSeconds=atof(args[++i].c_str());
        else if(hasValue && a=="--config") o.configPath=config::ToUtf8(args[++i]);
        else if(hasValue && a=="--releases") o.releasesFile=config::ToUtf8(args[++i]);  // For the tests.
        else if(hasValue && a=="--web-port") o.webPort=atoi(args[++i].c_str());
        else if(hasValue && a=="--web-bind") {
            o.webAddress=args[++i];
            if(inet_addr(o.webAddress.c_str())==INADDR_NONE) { fprintf(stderr,"--web-bind needs an IPv4 address like 0.0.0.0.\n"); return false; }
        }
        else if(a[0]!='-') o.folders.push_back(CleanFolder(a));
        else { fprintf(stderr,"Unknown option %s (-h lists them).\n",a.c_str()); return false; }
    }
    o.xboxFolder=FtpFolder(o.xboxFolder);
    return o.port>0 && o.port<65536 && o.ftpPort>0 && o.ftpPort<65536 && o.webPort>=0 && o.webPort<65536 && o.auroraWebPort>0 && o.auroraWebPort<65536;
}
}  // namespace

// users.h: another computer's users.ini merged into this one's (the sync).
bool nia::MergeUsersFile(const std::string& text, std::string& error) { return MergeUsersFileHere(text,error); }

// What the dashboard's sessions are signed with besides the password's hash
// (see web.h): kept next to the settings file but not in it, so a backup
// doesn't carry it. Without a settings file, a new one each start.
std::string SessionSecret(const Options& o) {
    if(o.configPath.empty()) return web::NewSecret();
    std::string path=config::FolderOf(o.configPath)+"session.key", secret;
    if(config::ReadFile(path,secret,256) && secret.size()>=32) return secret;
    secret=web::NewSecret();
    if(!config::WriteFile(path,secret,true)) Log("Couldn't write %s; logins last until NetDisc360 restarts.",config::FromUtf8(path).c_str());
    return secret;
}

#ifdef _WIN32
// Ctrl+C or the window closed: ServerStopping first, then Windows ends it.
BOOL WINAPI ConsoleClosing(DWORD) {
    ServerStopping();
    return FALSE;
}
#endif

// Runs the server; returns only when it can't (see app.h).
int RunServer(const std::vector<std::string>& args, const std::string& configPath, bool tray) {
    InTray=tray;
    StartedAt=Now();
    // The Docker image passes the FTP password here, so it doesn't show in
    // the process list; --ftp-password still wins.
    if(const char* password=getenv("NETDISC_FTP_PASSWORD")) Settings.ftpPassword=password;
    InDocker=getenv("NETDISC_DOCKER") && *getenv("NETDISC_DOCKER");
    Options o=Settings;
    if(!ParseArguments(args,o)) return 2;
    if(!configPath.empty()) o.configPath=configPath;
    CommandLine=o;
    Given.folders=!o.folders.empty(); Given.xboxes=!o.xboxes.empty();
    Given.ftp=getenv("NETDISC_FTP_PASSWORD") || o.ftpUser!=Options().ftpUser || o.ftpPassword!=Options().ftpPassword;
    bool fresh=!o.configPath.empty() && !LoadConfig(o);
    // Without a settings file nothing the wizard sets would be kept.
    if(o.configPath.empty()) o.wizardDone=true;
    if(o.folders.empty() && o.configPath.empty()) o.folders.push_back(".");
    // Docker's NETDISC_STATS=yes or no answers the statistics question
    // before it's asked; a choice made on the dashboard wins after that.
    if(const char* share=getenv("NETDISC_STATS")) {
        if(o.statsShare.empty() && (!strcmp(share,"yes") || !strcmp(share,"no"))) o.statsShare=share;
    }
    if(o.statsShare=="yes" && o.statsId.empty()) o.statsId=stats::NewInstall();
    stats::Open(o.configPath.empty() ? std::string() : config::FolderOf(o.configPath)+"stats.ini");
    if(const char* password=getenv("NETDISC_WEB_PASSWORD")) {
        if(*password) { web::SetPasswordHash(web::HashPassword(password)); PasswordFixed=true; }
    }
#ifdef _WIN32
    SetConsoleTitleA("NetDisc360");
    WSADATA wsa;
    if(WSAStartup(MAKEWORD(2,2),&wsa)) { fprintf(stderr,"Winsock didn't start.\n"); return 1; }
#endif
    Log("NetDisc360 %s%s%s, built %s %s.",NETDISC_VERSION,NETDISC_COMMIT[0] ? " " : "",NETDISC_COMMIT,__DATE__,__TIME__);
    if(!o.configPath.empty()) Log("Settings: %s",config::FromUtf8(o.configPath).c_str());
    if(!o.configPath.empty()) Log("Disc map: %s",config::FromUtf8(DiscMapPath(o.configPath)).c_str());
#ifdef _WIN32
    if(!o.configPath.empty()) StartLogFile(config::FolderOf(o.configPath)+"logs\\");
#else
    if(!o.configPath.empty()) StartLogFile(config::FolderOf(o.configPath)+"logs/");
#endif

    if(o.push || !o.launcherPath.empty()) {
        CanPush=o.launcherPath.empty() ? BuiltIn(IDR_LAUNCHER,Launcher) : LoadFile(o.launcherPath,Launcher);
        if(!o.launcherPath.empty() && !CanPush) { fprintf(stderr,"Can't read %s.\n",o.launcherPath.c_str()); return 2; }
        // boot.xex is optional: without it, each launcher mounts by itself.
        if(o.bootPath.empty()) BuiltIn(IDR_BOOT,Boot);
        else if(!LoadFile(o.bootPath,Boot)) { fprintf(stderr,"Can't read %s.\n",o.bootPath.c_str()); return 2; }
        // The party wheel app (party/), for OpenWheel; in Docker, next to the art.
        WheelAppBuiltIn=BuiltIn(IDR_PARTY_APP,WheelApp);
        if(!WheelAppBuiltIn) LoadFile("/usr/local/share/netdisc/party/default.xex",WheelApp);
        if(CanPush && !ExecutionInfoOffset(Launcher.data(),DWORD(Launcher.size()))) { fprintf(stderr,"The launcher XEX has no execution info header.\n"); return 2; }
        if(!CanPush && o.push) Log("This build has no launcher built in, so it won't update the Xbox (--launcher gives one).");
    }
    if(!CanPush) o.push=false;
    LoadAppArt(o);
    // The NetDisc360.xex the Health page can put on a console (see HealthFix).
    if(!o.pluginPath.empty() && !LoadFile(o.pluginPath,PluginFile)) { fprintf(stderr,"Can't read %s.\n",o.pluginPath.c_str()); return 2; }
    if(o.pluginPath.empty()) BuiltIn(IDR_PLUGIN,PluginFile);
    if(!PluginFile.empty() && !PluginFileGood()) Log("The NetDisc360.xex given doesn't load at 0x91C00000, so the Health page won't put it on consoles.");
#ifdef _WIN32
    if(!InTray) o.updateAuto=false;
#else
    o.updateAuto=false;
#endif
    std::string updatedFrom, updateTo;
    bool noted;
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        Settings=o;
        updatedFrom.swap(UpdatedFrom);
        updateTo.swap(UpdateTo);
        std::string backupName;
        backupName.swap(UpdateBackup);
        if(updatedFrom==NETDISC_VERSION && !updateTo.empty()) UpdateSkip=updateTo;  // It didn't take.
        else if(!updatedFrom.empty()) UpdateSkip.clear();
        noted=!o.configPath.empty() && NoteStart(updatedFrom,updatedFrom==NETDISC_VERSION ? updateTo : std::string(),backupName);
    }
    if(fresh || !updatedFrom.empty() || noted) Save();
    web::SetSessionSecret(SessionSecret(o));
    if(!updatedFrom.empty() && updatedFrom!=NETDISC_VERSION) {
        Log("Updated from NetDisc360 %s to %s.",updatedFrom.c_str(),NETDISC_VERSION);
        Event(EventGood,"Updated to NetDisc360 %s (from %s)",NETDISC_VERSION,updatedFrom.c_str());
    } else if(!updateTo.empty()) {
        Log("NetDisc360 %s didn't start after the update, so %s was put back. It won't install %s by itself.",updateTo.c_str(),NETDISC_VERSION,updateTo.c_str());
        Event(EventWarning,"NetDisc360 %s didn't start, so %s was put back; it won't install that version by itself",updateTo.c_str(),NETDISC_VERSION);
    }

    LoadPlays(o.configPath);
    LoadLastPlays(o.configPath);
    LoadOtherPlays(o);
    LoadConflicts(o);
    LoadFollowed(o);
    std::string where;
    for(size_t i=0;i<o.folders.size();++i) where+=(i ? ", " : "")+o.folders[i];
    std::vector<IsoFile> isos=Isos();
    if(o.folders.empty()) Log("No game folders yet; add them on the dashboard.");
    else {
        Log("%d game(s) in %s and subfolders:",int(isos.size()),where.c_str());
        for(size_t i=0;i<isos.size();++i) Log("  %s",isos[i].name.c_str());
        if(isos.empty()) Log("New games put there are served without a restart.");
    }
    Event(EventGood,"Server started, serving %s",Count(int(isos.size()),"game","games").c_str());

    SOCKET listener=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    int on=1;
#ifndef _WIN32
    setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,reinterpret_cast<const char*>(&on),sizeof(on));
#endif
    sockaddr_in at; memset(&at,0,sizeof(at)); at.sin_family=AF_INET; at.sin_port=htons(u_short(o.port));
    at.sin_addr.s_addr=htonl(o.pushOnce ? 0x7F000001 : 0);
    if(listener==INVALID_SOCKET || bind(listener,reinterpret_cast<sockaddr*>(&at),sizeof(at)) || listen(listener,16)) {
        Log("Can't listen on port %d (error %d). Is netiso-srv or another copy of this server still running?",o.port,WSAGetLastError());
        return 1;
    }
    (void)on;
    Log("Listening on port %d.",o.port);
    LogFacts();
#ifdef _WIN32
    if(!InTray) SetConsoleCtrlHandler(ConsoleClosing,TRUE);
#else
    {   // docker stop, Ctrl+C: ServerStopping first. Blocked here, before
        // the threads start, so only the waiting thread gets them.
        sigset_t stops;
        sigemptyset(&stops); sigaddset(&stops,SIGTERM); sigaddset(&stops,SIGINT);
        pthread_sigmask(SIG_BLOCK,&stops,NULL);
        std::thread([stops]() {
            int got=0;
            sigwait(&stops,&got);
            Log("Stopping.");
            ServerStopping();
            fflush(NULL);
            _Exit(0);
        }).detach();
    }
#endif
    // The consoles given are known before the dashboard answers, so a page
    // (or a test) asking about one right after the start finds it.
    for(size_t i=0;i<o.xboxes.size();++i) {
        Console* console=ConsoleAt(o.xboxes[i]);
        if(console && o.push) Log("Keeping %s on the Xbox at %s up to date.",o.xboxFolder.c_str(),console->text);
    }
    if(o.push && o.xboxes.empty()) Log("Keeping %s up to date on every Xbox that connects (or give --xbox).",o.xboxFolder.c_str());
    StartWeb(o,false);
    std::thread(WatchLoop).detach();
    std::thread(RateLoop).detach();
    std::thread(AuroraLoop).detach();
    std::thread(LiveLoop).detach();
    std::thread(RelayLoop).detach();
    std::thread(PingLoop).detach();
    std::thread(NamesLoop).detach();
    std::thread(HealthLoop).detach();
    std::thread(SizeLoop).detach();
#ifdef _WIN32
    std::thread(AwakeLoop).detach();
#endif
    std::thread(BackupLoop).detach();
    std::thread(SyncLoop).detach();
    std::thread(StatsLoop).detach();
    std::thread(SaveLoop).detach();
    std::thread(UpdateLoop).detach();
    std::thread(TuAutoLoop).detach();
    Serve(listener);
    return 0;
}

void ServerStopping() {
    Options o=Current();
    stats::Keep();
    std::vector<Console*> consoles=AllConsoles();
    for(size_t i=0;i<consoles.size();++i) PlayEnded(*consoles[i]);
    std::shared_ptr<std::atomic<int> > left(new std::atomic<int>(0));
    for(size_t i=0;i<consoles.size();++i) {
        Console* c=consoles[i];
        if(!c->marked.exchange(false)) continue;
        ++*left;
        std::thread([c,o,left]() {
            Busy busy(c);
            FtpClient ftp(c->address,o.ftpPort,o.ftpUser.c_str(),o.ftpPassword.c_str(),3);
            std::string helper=XboxAppFolder(o);
            std::vector<FtpEntry> files;
            bool shown=false;
            ftp.Delete((helper+"/"+OnlineMarker).c_str());
            if(o.restartAurora && ftp.List(helper.c_str(),files))
                for(size_t k=0;k<files.size();++k) if(!files[k].folder && !_stricmp(files[k].name.c_str(),ShownMarker)) shown=true;
            std::vector<unsigned char> state;
            if(shown && ftp.Retrieve((helper+"/"+ShownMarker).c_str(),state,64) && !std::string(state.begin(),state.end()).compare(0,6,"online"))
                RestartAurora(*c,o,"so its filter hides the PC games while NetDisc360 is off");
            ftp.Close();
            --*left;
        }).detach();
    }
    for(double until=Now()+5;*left>0 && Now()<until;) Sleep(100);
}

std::string ServerSummary() {
    int games;
    { std::lock_guard<std::mutex> hold(GamesListLock); games=int(GamesList.size()); }
    int playing=0;
    std::vector<Console*> consoles=AllConsoles();
    for(size_t i=0;i<consoles.size();++i) if(consoles[i]->connections>0) ++playing;
    int open=0;
    { std::lock_guard<std::mutex> hold(DuplicatesLock); for(size_t i=0;i<Conflicts.size();++i) open+=Conflicts[i].open; }
    std::string text=Count(games,"game","games");
    if(playing) text+=", "+Count(playing,"console","consoles")+" connected";
    if(open) text+=", "+Count(open,"game","games")+" to choose a copy of";
    return text;
}

std::string ServerProblem() {
    std::lock_guard<std::mutex> hold(LogLock);
    return LogLines.empty() ? std::string() : LogLines.back().text.substr(9);
}

bool FirstTrayStart() {
    {
        std::lock_guard<std::mutex> hold(SettingsLock);
        if(Settings.toldTray) return false;
        Settings.toldTray=true;
    }
    Save();
    return true;
}

// netdisc --compress [--whole] <ISO or archive> ...: compresses each disc
// as the dashboard does, here and now.
int CompressCommand(const std::vector<std::string>& args) {
    bool whole=false; int failed=0;
    for(size_t i=0;i<args.size();++i) {
        if(args[i]=="--whole") { whole=true; continue; }
        const std::string& path=args[i];
        std::vector<std::pair<int,std::string> > jobs;
        if(IsArchiveName(path)) {
            std::vector<ArchiveDisc> discs; std::string error;
            if(!ListArchive(path,discs,error)) { fprintf(stderr,"%s: %s.\n",path.c_str(),error.c_str()); ++failed; continue; }
            if(discs.empty()) { fprintf(stderr,"%s: there is no ISO in it.\n",path.c_str()); ++failed; continue; }
            for(size_t d=0;d<discs.size();++d) jobs.push_back(std::make_pair(int(d),CsoPathFor(path,discs,d)));
        } else jobs.push_back(std::make_pair(-1,CsoPathFor(path)));
        for(size_t k=0;k<jobs.size();++k) {
            CompressProgress progress; CompressResult result; std::string error;
            std::atomic<bool> finished(false);
            double began=Now();
            std::thread show([&] {
                static const char* const Steps[]={ "reading the file table", "compressing", "checking" };
                while(!finished) {
                    U64 total=progress.total, done=progress.done;
                    printf("\r%s: %s %3.0f%%   ",jobs[k].second.c_str(),Steps[std::min(2,std::max(0,progress.step.load()))],total ? 100.0*double(done)/double(total) : 0.0);
                    fflush(stdout);
                    for(int t=0;t<10 && !finished;++t) Sleep(100);
                }
            });
            bool ok=CompressDisc(path,jobs[k].first,jobs[k].second,whole,progress,NULL,result,error);
            finished=true; show.join();
            if(!ok) { printf("\n"); fprintf(stderr,"%s: %s.\n",path.c_str(),error.c_str()); ++failed; continue; }
            printf("\r%s: %s of %s (the files use %s)%s, in %.0f s.\n",jobs[k].second.c_str(),GB(result.outputBytes).c_str(),GB(result.imageBytes).c_str(),
                   GB(result.keptBytes).c_str(),result.whole ? ", kept whole: its file table couldn't be read" : "",Now()-began);
        }
    }
    return failed ? 1 : 0;
}

int main(int argc, char** argv) {
#ifdef _WIN32
    // With options, this attaches to the command prompt it was started from
    // (the exe has no console of its own), so --compress has somewhere to print.
    int tray=TrayMain(argc,argv);
    if(tray>=0) return tray;
#endif
    if(argc>=3 && !strcmp(argv[1],"--compress")) return CompressCommand(std::vector<std::string>(argv+2,argv+argc));
    std::vector<std::string> args(argv+1,argv+argc);
    int code=RunServer(args,"",false);
#ifdef _WIN32
    // Started from Explorer: keep the window open to show why it stopped.
    DWORD processes[2];
    if(code && GetConsoleProcessList(processes,2)==1) { printf("Press Enter to close."); getchar(); }
#endif
    return code;
}
