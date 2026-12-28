// NetDisc360.xex: the DashLaunch plugin on the console (called NetIsoTiles.xex
// before). It is the disc drive that plays games from the server (disc.cpp,
// in place of cOz's NetISO.xex), and it looks after the game tiles: disc
// swaps, the Guide, and the launches below.
//
// What follows is how the tile part came about, when NetISO.xex was still the
// disc drive; with NetISO.xex loaded, all of it still applies.
//
// Whenever the game launcher (launcher/main.cpp) asked the NetISO plugin to
// mount, the Guide was dead until the next reboot: right after the mount,
// back in Aurora and in the game, with or without Nova.xex, whatever started
// the game (seen on the console). The same mount from Aurora's file browser,
// done while Aurora runs, keeps the Guide. So this plugin does the mount from
// Aurora, before Aurora goes away: it hooks xam's two launch calls, which
// Aurora.xex 0.7b.2 starts tiles with (XamLoaderLaunchTitle, ordinal 420,
// through XLaunchNewImage, and XamLoaderLaunchTitleEx, 421). When the XEX to
// start is default.xex in a folder whose netiso.ini names an ISO, it mounts
// that ISO on Aurora's thread, reaching the plugin's folders by their device
// path, waits until the disc is the game, and starts Dvd:\default.xex the way
// Aurora's disc entry does. It also keeps NetISO from calling
// XamAppUnloadSelf for mounts that don't come from the Guide (see below). Every other launch, and
// a tile it can't mount, goes on to xam unchanged, so the tile's launcher
// still runs as before when the plugin can't help.
//
// That unload call turned out to be what killed the Guide, and with it
// skipped the launcher's own mount keeps the Guide too (seen on the console).
// So tiles now go to their launcher, which shows the loading screen and can
// be cancelled at every step; tiles=aurora in a game's netiso.ini still
// mounts from inside Aurora.
//
// A game started from a tile that asks for another of its discs gets that
// disc's ISO mounted (see Disc swaps below), an original Xbox game starts in
// the emulator version its netiso.ini names (see Original Xbox emulator
// below) and finds System Link games with Aurora's LiNK off (see Original
// Xbox System Link below), and, with NetISO.xex loaded, NetISO's read size
// and receive buffer are raised at start-up (see NetDisc360.ini below).
#include <xtl.h>
#include <ppcintrinsics.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "../shared/isvr.h"
#include "identity.h"
#include "../server/version.h"
#include "../shared/build_id.h"
#include "disc.h"
#include "profiles_job.h"

struct KernelString { USHORT length,capacity; char* text; };
extern "C" LONG __stdcall ObCreateSymbolicLink(KernelString* link,KernelString* device);
extern "C" LONG __stdcall ObDeleteSymbolicLink(KernelString* link);
// The kernel's file calls, for device paths (\Device\...), which the Win32
// ones don't take.
struct ObjectAttributes { HANDLE root; KernelString* name; ULONG attributes; };
struct IoStatusBlock { LONG status; ULONG_PTR information; };
struct DirectoryInfo { ULONG next,index; LARGE_INTEGER created,accessed,written,changed,size,allocated; ULONG attributes,nameLength; char name[MAX_PATH]; };
extern "C" LONG __stdcall NtOpenFile(HANDLE* handle,ACCESS_MASK access,ObjectAttributes* attributes,IoStatusBlock* status,ULONG share,ULONG options);
extern "C" LONG __stdcall NtQueryDirectoryFile(HANDLE handle,HANDLE event,void* apc,void* context,IoStatusBlock* status,void* info,ULONG length,KernelString* pattern,BOOLEAN restart);
extern "C" LONG __stdcall NtReadFile(HANDLE handle,HANDLE event,void* apc,void* context,IoStatusBlock* status,void* buffer,ULONG length,LARGE_INTEGER* offset);
extern "C" LONG __stdcall NtClose(HANDLE handle);
extern "C" LONG __stdcall NtCreateFile(HANDLE* handle,ACCESS_MASK access,ObjectAttributes* attributes,IoStatusBlock* status,LARGE_INTEGER* size,ULONG fileAttributes,ULONG share,ULONG disposition,ULONG options);
extern "C" LONG __stdcall NtWriteFile(HANDLE handle,HANDLE event,void* apc,void* context,IoStatusBlock* status,const void* buffer,ULONG length,LARGE_INTEGER* offset);
extern "C" LONG __stdcall KeSetEvent(void* event,LONG increment,BOOLEAN wait);
static const LONG NoMoreFiles=LONG(0x80000006);
extern "C" LONG __stdcall ExCreateThread(HANDLE* handle,DWORD stackSize,DWORD* threadId,void* apiStartup,LPTHREAD_START_ROUTINE start,void* parameter,DWORD flags);
static const DWORD SystemThread=2; // ExCreateThread: run in the system process
extern "C" LONG __stdcall XexGetModuleHandle(const char* name,HANDLE* module);
extern "C" UCHAR __stdcall KeGetCurrentProcessType();
extern "C" BOOLEAN __stdcall MmIsAddressValid(void* address);
static const UCHAR SystemProcess=2;
extern "C" LONG __stdcall XexGetProcedureAddress(HANDLE module,DWORD ordinal,void** address);

typedef DWORD (*LaunchTitle)(const char* path,DWORD flags);
typedef DWORD (*LaunchTitleEx)(const char* path,const char* mountPath,const char* commandLine,DWORD flags);
// xam.xex 656, called the way Aurora shows its own notices (type 0x22, any
// user, area 1).
typedef void (*QueueNotice)(DWORD type,DWORD user,unsigned __int64 areas,const wchar_t* text,void* context);
static const DWORD LaunchTitleOrdinal=420,LaunchTitleExOrdinal=421,QueueNoticeOrdinal=656;
static QueueNotice Notice=NULL;

static const char IniName[]="netiso.ini",LogName[]="netiso.log",GameXex[]="default.xex",InstallName[]="install.ini";
// The plugin's folders and the disc are reached by their device paths, the
// way Aurora's file browser reaches them, with no drive links of our own.
// The launcher's mount, through drive links it created and Win32 listings,
// killed the Guide every time while the file browser's never did (seen on
// the console), so this keeps to the browser's way of asking.
static const char IsoDevice[]="\\Device\\NetIso",DiscDevice[]="\\Device\\Cdrom0";
static const char DiscXex[]="\\Device\\Cdrom0\\default.xex";
// A tile given as a device path (\Device\...) is read through this link to its folder.
static const char TileLink[]="\\??\\NIsoT:",TileRoot[]="NIsoT:";
// Aurora's disc entry links Dvd: to \Device\Cdrom0 and starts the disc with
// XLaunchNewImage("Dvd:\default.xex",0), which is XamLoaderLaunchTitle with
// flags 0 (read from Aurora.xex 0.7b.2).
static const char AuroraDiscLink[]="\\??\\Dvd:",AuroraDiscXex[]="Dvd:\\default.xex";
static const char MountFolder[]="Mount";
// After the mount the plugin fakes a tray open and close on its own thread,
// and the console then reads the new disc. Reading the disc meanwhile broke
// the game the launcher started, so the disc is left alone this long first.
static const int QuietMs=5000,MountWaitMs=30000,PollMs=500,MaxNames=4,MaxEntries=100000;

// ---- Hooks ----

// Jump through r11: lis r11,high; ori r11,r11,low; mtctr r11; bctr.
static void WriteJump(DWORD* at,DWORD target) {
    at[0]=0x3D600000|(target>>16);
    at[1]=0x616B0000|(target&0xFFFF);
    at[2]=0x7D6903A6;
    at[3]=0x4E800420;
}
static void FlushCode(void* at,DWORD size) {
    // The RXDK's ppcintrinsics.h has neither __icbi nor __isync; isync is emitted by its opcode.
    for(DWORD offset=0;offset<size;offset+=4) { __dcbst(offset,at); __sync(); }
    __sync(); __emit(0x4C00012C); // isync
}

// Code space for the two trampolines and for a copy of the compiler's
// register save routine, which xam functions often call (bl) in their first
// instructions. Written at start-up; the numbers only keep each body
// different, so the linker can't fold them into one.
static __declspec(naked) void LaunchTitleStub() {
    __asm {
        li r3,0x101
        li r3,0x102
        li r3,0x103
        li r3,0x104
        li r3,0x105
        li r3,0x106
        li r3,0x107
        li r3,0x108
    }
}
static __declspec(naked) void LaunchTitleExStub() {
    __asm {
        li r3,0x201
        li r3,0x202
        li r3,0x203
        li r3,0x204
        li r3,0x205
        li r3,0x206
        li r3,0x207
        li r3,0x208
    }
}
static __declspec(naked) void SaveRegisters() {
    __asm {
        li r3,0x301
        li r3,0x302
        li r3,0x303
        li r3,0x304
        li r3,0x305
        li r3,0x306
        li r3,0x307
        li r3,0x308
        li r3,0x309
        li r3,0x30A
        li r3,0x30B
        li r3,0x30C
        li r3,0x30D
        li r3,0x30E
        li r3,0x30F
        li r3,0x310
        li r3,0x311
        li r3,0x312
        li r3,0x313
        li r3,0x314
    }
}
// __savegprlr_14..31: std r14,-0x98(r1) ... std r31,-0x10(r1), then
// stw r12,-8(r1) and blr. Entering at rN saves rN..r31 and the return address.
static void WriteSaveRegisters() {
    DWORD* code=(DWORD*)SaveRegisters;
    for(DWORD r=14;r<=31;++r) code[r-14]=0xF8010000|(r<<21)|((0x10000-0x98+(r-14)*8)&0xFFFC);
    code[18]=0x91810000|(0x10000-8);
    code[19]=0x4E800020;
    FlushCode(code,20*4);
}

struct Hook { DWORD* function; DWORD original[4]; DWORD* stub; bool on; };
static Hook LaunchTitleHook={0},LaunchTitleExHook={0};

static const DWORD Bctr=0x4E800420;
static DWORD BranchTarget(DWORD instruction,const DWORD* at) {
    LONG offset=LONG(instruction&0x03FFFFFC);
    if(offset&0x02000000) offset-=0x04000000;
    return DWORD((const BYTE*)at+offset);
}
// A relative bl among the copied instructions is a call to xam's own copy of
// the register save routine; it becomes a call to ours. Returns 0 for other
// relative branches, which a copy can't run from elsewhere.
static DWORD Relocate(DWORD instruction,const DWORD* from,const DWORD* to) {
    DWORD opcode=instruction>>26;
    if(opcode==16) return 0; // bc
    if(opcode!=18) return instruction;
    if((instruction&3)!=1) return 0;
    DWORD target=*(const DWORD*)BranchTarget(instruction,from);
    const DWORD* ours=(const DWORD*)SaveRegisters;
    for(int i=0;i<19;++i) if(ours[i]==target) return 0x48000001|(DWORD((const BYTE*)&ours[i]-(const BYTE*)to)&0x03FFFFFC);
    return 0;
}
// The stub sets ctr to the function's fifth instruction (lis/addi/mtctr r11,
// before the copies, which may set r11 for the rest of the function), runs
// the first four, and branches there with bctr. A b as the fourth (a wrapper
// that goes on into another function) becomes that bctr, to b's target. A
// function that ends within its first three instructions is too short for
// the four-instruction jump and isn't hooked.
static bool HookStart(Hook& hook,DWORD ordinal,void* destination,void* stub) {
    HANDLE xam=NULL; void* address=NULL;
    if(XexGetModuleHandle("xam.xex",&xam)<0 || XexGetProcedureAddress(xam,ordinal,&address)<0 || !address) return false;
    DWORD* function=(DWORD*)address; DWORD* code=(DWORD*)stub;
    DWORD next=DWORD(&function[4]);
    for(int i=0;i<4;++i) {
        DWORD instruction=function[i],opcode=instruction>>26;
        bool jump=opcode==18 && (instruction&3)==0;
        DWORD kind=(instruction>>1)&0x3FF; // bclr 16, bcctr 528
        bool leaves=jump || (opcode==19 && (kind==16||kind==528) && (instruction&0x02800000)==0x02800000); // b, blr, bctr
        if(leaves && i<3) return false;
        if(jump) { next=BranchTarget(instruction,&function[i]); code[3+i]=Bctr; continue; }
        DWORD moved=Relocate(instruction,&function[i],&code[3+i]);
        if(!moved) return false;
        code[3+i]=moved;
    }
    code[0]=0x3D600000|(((next>>16)+((next&0x8000)?1:0))&0xFFFF);
    code[1]=0x396B0000|(next&0xFFFF);
    code[2]=0x7D6903A6;
    code[7]=Bctr;
    FlushCode(code,8*4);
    memcpy(hook.original,function,sizeof(hook.original));
    hook.function=function; hook.stub=code;
    WriteJump(function,DWORD(destination));
    FlushCode(function,4*4);
    hook.on=true;
    return true;
}
static void Unhook(Hook& hook) {
    if(!hook.on) return;
    memcpy(hook.function,hook.original,sizeof(hook.original));
    FlushCode(hook.function,4*4);
    hook.on=false;
}

// ---- Log ----

// Appended to the tile's netiso.log, in the launcher's format.
static HANDLE Log=INVALID_HANDLE_VALUE;
static char LogLine[1024];
static void Write(const char* text) {
    if(Log==INVALID_HANDLE_VALUE) return;
    DWORD done=0; WriteFile(Log,text,strlen(text),&done,NULL);
}
static void Note(const char* format,...) {
    if(Log==INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t; GetLocalTime(&t);
    int length=sprintf_s(LogLine,"%02u:%02u:%02u.%03u ",t.wHour,t.wMinute,t.wSecond,t.wMilliseconds);
    va_list args; va_start(args,format);
    int more=_vsnprintf_s(LogLine+length,sizeof(LogLine)-length-2,_TRUNCATE,format,args);
    va_end(args);
    length+=more<0 ? int(strlen(LogLine+length)) : more;
    strcpy_s(LogLine+length,sizeof(LogLine)-length,"\r\n");
    Write(LogLine);
}
static void OpenLog(const char* folder) {
    char path[MAX_PATH]; sprintf_s(path,"%s\\%s",folder,LogName);
    Log=CreateFile(path,GENERIC_WRITE,FILE_SHARE_READ,NULL,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
    if(Log==INVALID_HANDLE_VALUE) return;
    SetFilePointer(Log,0,NULL,FILE_END);
    SYSTEMTIME t; GetLocalTime(&t);
    DWORD up=GetTickCount()/1000;
    Write("\r\n");
    Note("==== %04u-%02u-%02u, NetDisc360 plugin built %s %s, console up %lu:%02lu:%02lu ====",
         t.wYear,t.wMonth,t.wDay,__DATE__,__TIME__,up/3600,up/60%60,up%60);
}
static void CloseLog() {
    if(Log!=INVALID_HANDLE_VALUE) { CloseHandle(Log); Log=INVALID_HANDLE_VALUE; }
}

// A notice on screen, like Aurora's own.
static void Show(const char* text) {
    if(!Notice) return;
    static wchar_t wide[128];
    int i=0;
    for(;text[i] && i<127;++i) wide[i]=wchar_t((unsigned char)text[i]);
    wide[i]=0;
    Notice(0x22,0xFF,1,wide,NULL);
}
// Logged and shown.
static void Tell(const char* text) {
    Note("Notice: %s",text);
    Show(text);
}

// ---- NetISO's unload call ----

// Right after every mount request, NetISO.xex 1.0 calls XamAppUnloadSelf
// (xam 581) on the thread that asked (0x91104dc4, read from the binary).
// Asked from the file browser opened from the Guide, that closes the Guide,
// as NetISO's readme describes. Every mount asked from anywhere else (the
// launcher, the helper, this plugin on Aurora's thread) left the Guide dead
// until reboot, and so did a failed one (seen on the console); that this
// call is why is inferred, since there is no Guide app to close there. So
// NetISO's import of it is pointed here: title threads (Aurora's and the
// games') skip it, and system threads such as the Guide's still get it.
static const DWORD AppUnloadSelfOrdinal=581;
static DWORD* const UnloadThunk=(DWORD*)0x9110c12c;
static const DWORD* const UnloadCall=(const DWORD*)0x91104dc0;
static DWORD UnloadThunkCode[4];
typedef DWORD (*AppUnload)(DWORD,DWORD,DWORD,DWORD);
static AppUnload AppUnloadSelf=NULL;
static volatile LONG UnloadsSkipped=0;
static DWORD UnloadHooked(DWORD a,DWORD b,DWORD c,DWORD d) {
    if(KeGetCurrentProcessType()!=SystemProcess) { InterlockedIncrement(&UnloadsSkipped); return 0; }
    return AppUnloadSelf(a,b,c,d);
}
// Points NetISO's import of XamAppUnloadSelf at UnloadHooked, once. Checks
// that NetISO 1.0 is where it was read: the mount call and the unload call
// in its directory handler, and a thunk that jumps to xam's export.
static const char* PatchUnload() {
    if(AppUnloadSelf) return NULL;
    HANDLE module=NULL; void* target=NULL;
    if(XexGetModuleHandle("NetISO.xex",&module)<0) return "NetISO.xex isn't loaded";
    if(XexGetModuleHandle("xam.xex",&module)<0 || XexGetProcedureAddress(module,AppUnloadSelfOrdinal,&target)<0) return "no XamAppUnloadSelf in xam";
    if(!MmIsAddressValid((void*)UnloadCall) || !MmIsAddressValid(UnloadThunk)) return "NetISO isn't at 0x91100000";
    if(UnloadCall[0]!=0x4BFFFDC1 || UnloadCall[1]!=0x48007369) return "NetISO's mount code isn't 1.0's";
    const DWORD* t=UnloadThunk;
    if((t[0]&0xFFFF0000)!=0x3D600000 || t[2]!=0x7D6903A6 || t[3]!=0x4E800420) return "NetISO's import isn't a thunk";
    DWORD high=(t[0]&0xFFFF)<<16,low=t[1]&0xFFFF,jump=0;
    if((t[1]>>16)==0x616B) jump=high|low; // ori r11,r11,low
    else if((t[1]>>16)==0x396B) jump=high+DWORD(int(short(low))); // addi r11,r11,low
    if(jump!=DWORD(target)) return "NetISO's import doesn't lead to XamAppUnloadSelf";
    memcpy(UnloadThunkCode,UnloadThunk,sizeof(UnloadThunkCode));
    AppUnloadSelf=(AppUnload)target;
    WriteJump(UnloadThunk,DWORD(UnloadHooked));
    FlushCode(UnloadThunk,sizeof(UnloadThunkCode));
    return NULL;
}
static void UnpatchUnload() {
    if(!AppUnloadSelf) return;
    memcpy(UnloadThunk,UnloadThunkCode,sizeof(UnloadThunkCode));
    FlushCode(UnloadThunk,sizeof(UnloadThunkCode));
    AppUnloadSelf=NULL;
}

// ---- Mounting ----

static LONG LinkDrive(const char* name,const char* device) {
    static char nameText[32],deviceText[MAX_PATH]; strcpy_s(nameText,name); strcpy_s(deviceText,device);
    KernelString link={USHORT(strlen(nameText)),USHORT(sizeof(nameText)),nameText};
    KernelString target={USHORT(strlen(deviceText)),USHORT(sizeof(deviceText)),deviceText};
    ObDeleteSymbolicLink(&link);
    return ObCreateSymbolicLink(&link,&target);
}
static void UnlinkDrive(const char* name) {
    static char nameText[32]; strcpy_s(nameText,name);
    KernelString link={USHORT(strlen(nameText)),USHORT(sizeof(nameText)),nameText};
    ObDeleteSymbolicLink(&link);
}

static bool ReadText(const char* path,char* text,DWORD capacity) {
    text[0]=0;
    HANDLE file=CreateFile(path,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
    if(file==INVALID_HANDLE_VALUE) return false;
    DWORD done=0; BOOL ok=ReadFile(file,text,capacity-1,&done,NULL);
    CloseHandle(file);
    text[ok ? done : 0]=0;
    return ok!=FALSE;
}
// Same rules as nia::IniValue in shared/library.cpp.
static bool IniValue(const char* text,const char* key,char* value,size_t capacity) {
    size_t keyLength=strlen(key);
    for(const char* line=text;line && *line;) {
        const char* end=line+strcspn(line,"\r\n");
        if(size_t(end-line)>keyLength && line[keyLength]=='=' && !_strnicmp(line,key,keyLength)) {
            size_t length=size_t(end-line)-keyLength-1;
            if(length>=capacity) return false;
            memcpy(value,line+keyLength+1,length); value[length]=0;
            return true;
        }
        line=end+strspn(end,"\r\n");
    }
    return false;
}

struct Settings { char iso[MAX_PATH]; DWORD titleId,mediaId; };
static bool ReadSettings(const char* ini,Settings& settings) {
    memset(&settings,0,sizeof(settings));
    char value[32];
    IniValue(ini,"iso",settings.iso,sizeof(settings.iso));
    if(IniValue(ini,"title_id",value,sizeof(value))) settings.titleId=strtoul(value,NULL,16);
    if(IniValue(ini,"media_id",value,sizeof(value))) settings.mediaId=strtoul(value,NULL,16);
    return settings.iso[0] && settings.titleId;
}

// Opens a folder or a file by its device path, read-only and synchronous.
static LONG OpenPath(const char* path,bool folder,HANDLE& handle) {
    char text[MAX_PATH]; strcpy_s(text,path);
    KernelString name={USHORT(strlen(text)),USHORT(sizeof(text)),text};
    ObjectAttributes attributes={NULL,&name,0x40}; // OBJ_CASE_INSENSITIVE
    IoStatusBlock status={0,0};
    handle=NULL;
    // FILE_LIST_DIRECTORY or FILE_READ_DATA (both 1) with SYNCHRONIZE;
    // FILE_DIRECTORY_FILE or FILE_NON_DIRECTORY_FILE, with FILE_SYNCHRONOUS_IO_NONALERT.
    return NtOpenFile(&handle,0x100001,&attributes,&status,folder ? 3 : 1,folder ? 0x21 : 0x60);
}

// Title ID, Media ID and disc number from the execution info header
// (0x40006) of the default.xex on the disc that is in the drive now.
static DWORD Header[4096]; // The XEX header, 16 KB; its directory is at the start.
static bool DiscIds(DWORD& titleId,DWORD& mediaId,int* disc=NULL) {
    HANDLE file;
    if(OpenPath(DiscXex,false,file)<0) return false;
    IoStatusBlock status={0,0}; LARGE_INTEGER offset; offset.QuadPart=0;
    LONG read=NtReadFile(file,NULL,NULL,NULL,&status,Header,sizeof(Header),&offset);
    NtClose(file);
    if(read<0 || status.information<24 || memcmp(Header,"XEX2",4)) return false;
    DWORD count=Header[5];
    for(DWORD i=0;i<count&&i<64;++i) {
        if(24+i*8+8>status.information) break;
        if(Header[6+i*2]!=0x40006) continue;
        DWORD at=Header[7+i*2]; // media ID, version, base version, title ID, platform, type, disc, discs
        if(at>status.information || status.information-at<20) break;
        mediaId=Header[at/4]; titleId=Header[at/4+3];
        if(disc) *disc=int((Header[at/4+4]>>8)&0xFF);
        return true;
    }
    return false;
}
static bool DiscIsGame(const Settings& settings) {
    DWORD titleId=0,mediaId=0;
    if(!DiscIds(titleId,mediaId)) return false;
    return titleId==settings.titleId&&(!settings.mediaId||mediaId==settings.mediaId);
}

static char Names[MaxNames][MAX_PATH];
static DirectoryInfo Entry;
// One directory query, returning one entry. The first names the pattern *
// and restarts the scan, as FindFirstFile does.
static LONG QueryFolder(HANDLE handle,bool first) {
    static char all[]="*";
    KernelString pattern={1,sizeof(all),all};
    IoStatusBlock io={0,0};
    return NtQueryDirectoryFile(handle,NULL,NULL,NULL,&io,&Entry,sizeof(Entry),first ? &pattern : NULL,first);
}
// Opens a folder with a trailing backslash, as FindFirstFile and the Guide's
// file browser open it (the server saw both mounts as <iso>\Mount\). Without
// it NetISO's drive answers for the folder above: listing the root never
// finished (Aurora hung), \Device\NetIso\<iso> listed the ISO's own name, and
// listing <iso>\Mount returned nothing and didn't mount; all seen on the
// console.
static LONG OpenFolder(const char* folder,HANDLE& handle) {
    char path[MAX_PATH]; sprintf_s(path,"%s\\",folder);
    return OpenPath(path,true,handle);
}
// Lists a folder by device path and keeps only the entry named want (any
// case) in Names, so a library of thousands of ISOs needs no room for every
// name; the number of entries listed, or -1 when it can't be opened. Stops
// after MaxEntries, or if an entry comes back twice in a row.
static int NamesKept=0;
static char LastName[MAX_PATH];
static int ListFolder(const char* folder,const char* want) {
    NamesKept=0; LastName[0]=0;
    HANDLE handle;
    LONG status=OpenFolder(folder,handle);
    if(status<0) { Note("%s: can't open (status %08X)",folder,status); return -1; }
    int count=0;
    for(;;) {
        LONG result=QueryFolder(handle,count==0);
        if(result<0) { if(result!=NoMoreFiles) Note("%s: listing stopped (status %08X)",folder,result); break; }
        if(count==MaxEntries) { Note("%s: more than %d entries; stopping there.",folder,MaxEntries); break; }
        char name[MAX_PATH];
        DWORD length=Entry.nameLength<MAX_PATH-1 ? Entry.nameLength : MAX_PATH-1;
        memcpy(name,Entry.name,length); name[length]=0;
        if(count && !strcmp(name,LastName)) { Note("%s: %s came back twice; stopping.",folder,name); break; }
        strcpy_s(LastName,name);
        if(want && !_stricmp(name,want) && NamesKept<MaxNames) strcpy_s(Names[NamesKept++],name);
        ++count;
    }
    NtClose(handle);
    Note("%s: %d entries",folder,count);
    return count;
}
// One of the names the last ListFolder kept, as the server spells it.
static const char* FindName(const char* name) {
    for(int i=0;i<NamesKept;++i) if(!_stricmp(Names[i],name)) return Names[i];
    return NULL;
}
// The ISO's Mount folder, \Device\NetIso\<iso>\Mount, after listing the root
// and the ISO's folder on the way, as Aurora's file browser does. Listing
// these folders doesn't mount. isoFolder gets the ISO's own folder.
static bool FindMountFolder(const Settings& settings,char* folder,size_t capacity,char* isoFolder) {
    isoFolder[0]=0;
    int count=ListFolder(IsoDevice,settings.iso);
    if(count<0) return false;
    const char* iso=FindName(settings.iso);
    if(!iso) { Note("The server doesn't list %s.",settings.iso); return false; }
    sprintf_s(isoFolder,capacity,"%s\\%s",IsoDevice,iso);
    count=ListFolder(isoFolder,MountFolder);
    if(count>=0 && !FindName(MountFolder)) Note("%s doesn't list %s; asking for it anyway.",isoFolder,MountFolder);
    sprintf_s(folder,capacity,"%s\\%s",isoFolder,MountFolder);
    return true;
}
// Opening and listing a Mount folder mounts: the plugin swaps the disc before
// the listing returns (empty), then fakes the tray open and close.
static bool ListMountFolder(const char* folder) {
    HANDLE handle;
    LONG status=OpenFolder(folder,handle);
    if(status<0) { Note("%s: can't open (status %08X)",folder,status); return false; }
    LONG result=QueryFolder(handle,true);
    Note("%s: listed (status %08X)",folder,result);
    NtClose(handle);
    return true;
}

static char Folder[MAX_PATH],Ini[2048];

// ---- Server ----

// "192.168.1.20" or "192.168.1.20:4323", as in the launcher.
static bool ParseServer(const char* text,DWORD& address,int& port) {
    char host[64];
    if(strlen(text)>=sizeof(host)) return false; // Longer than any address; strcpy_s would end Aurora.
    strcpy_s(host,text);
    char* colon=strchr(host,':');
    if(colon) { *colon=0; port=atoi(colon+1); if(port<1||port>65535) return false; }
    size_t length=strlen(host);
    while(length && (host[length-1]==' '||host[length-1]=='\t')) host[--length]=0;
    address=inet_addr(host);
    return address!=INADDR_NONE && address!=0;
}
static bool ReadDeviceText(const char* path,char* text,DWORD capacity) {
    text[0]=0;
    HANDLE file;
    if(OpenPath(path,false,file)<0) return false;
    IoStatusBlock status={0,0}; LARGE_INTEGER offset; offset.QuadPart=0;
    LONG read=NtReadFile(file,NULL,NULL,NULL,&status,text,capacity-1,&offset);
    NtClose(file);
    if(read<0) return false;
    text[status.information]=0;
    return true;
}
// ---- Settings files ----

// The folder DashLaunch loaded this plugin from (launch.ini's plugin line),
// as \Device\..., with its backslash; empty when unknown. Its settings and
// the server's address sit next to it (as NetISO.xex.txt sat next to
// NetISO.xex), or on the root of Usb0: or Hdd1:.
static char OwnFolder[MAX_PATH]="";
static void FindOwnFolder(HANDLE module) {
    // The module handle is its loader entry, with FullDllName (a
    // UNICODE_STRING: length in bytes, capacity, text) at 0x24.
    const BYTE* entry=(const BYTE*)module;
    if(!entry || !MmIsAddressValid((void*)entry) || !MmIsAddressValid((void*)(entry+0x2B))) return;
    USHORT bytes=*(const USHORT*)(entry+0x24);
    const WCHAR* name=*(const WCHAR* const*)(entry+0x28);
    if(!bytes || !name || !MmIsAddressValid((void*)name) || !MmIsAddressValid((void*)((const BYTE*)name+bytes-1))) return;
    char path[MAX_PATH]; size_t length=0;
    for(size_t i=0;i<size_t(bytes/2) && length+1<sizeof(path);++i) path[length++]=name[i]>0 && name[i]<128 ? char(name[i]) : '?';
    path[length]=0;
    char* slash=strrchr(path,'\\');
    if(!slash || path[0]!='\\' || strchr(path,'?')) return; // Only a kernel path, like \Device\Mass0\NetDisc360.xex.
    slash[1]=0;
    strcpy_s(OwnFolder,path);
}

// The settings below are read from NetDisc360.ini: the first one found of
// the one next to this plugin and those on the root of Usb0: and Hdd1:
// (NetIsoTiles.ini, its name before, if there is none). Returns which file
// set key, or NULL.
static const char* TuningValue(const char* key,char* value,size_t capacity) {
    char own[2][MAX_PATH];
    const char* files[6]={NULL,"\\Device\\Mass0\\NetDisc360.ini","\\Device\\Harddisk0\\Partition1\\NetDisc360.ini",
                          NULL,"\\Device\\Mass0\\NetIsoTiles.ini","\\Device\\Harddisk0\\Partition1\\NetIsoTiles.ini"};
    if(OwnFolder[0]) {
        sprintf_s(own[0],"%sNetDisc360.ini",OwnFolder); files[0]=own[0];
        sprintf_s(own[1],"%sNetIsoTiles.ini",OwnFolder); files[3]=own[1];
    }
    for(int i=0;i<6;++i) {
        char text[1024];
        if(!files[i] || !ReadDeviceText(files[i],text,sizeof(text))) continue;
        return IniValue(text,key,value,capacity) ? files[i] : NULL;
    }
    return NULL;
}
// The server the console uses: server= in NetDisc360.ini, else the first
// line of NetISO.xex.txt next to this plugin or on the root of Hdd1: or
// Usb0: (as NetISO.xex read it). from names where it was found.
static bool PluginServer(DWORD& address,int& port,char* from,size_t capacity) {
    char value[64];
    if(const char* file=TuningValue("server",value,sizeof(value))) {
        if(ParseServer(value,address,port)) { sprintf_s(from,capacity,"server= in %s",file); return true; }
        sprintf_s(from,capacity,"server=%s in %s isn't an IPv4 address",value,file);
        return false;
    }
    char own[MAX_PATH]="";
    if(OwnFolder[0]) sprintf_s(own,"%sNetISO.xex.txt",OwnFolder);
    const char* const files[]={own,"\\Device\\Harddisk0\\Partition1\\netiso.xex.txt","\\Device\\Mass0\\netiso.xex.txt"};
    for(int i=0;i<int(sizeof(files)/sizeof(files[0]));++i) {
        char text[128];
        if(!files[i][0] || !ReadDeviceText(files[i],text,sizeof(text))) continue;
        text[strcspn(text,"\r\n")]=0;
        if(ParseServer(text,address,port)) { sprintf_s(from,capacity,"%s",files[i]); return true; }
    }
    strcpy_s(from,capacity,"no server= in NetDisc360.ini and no NetISO.xex.txt");
    return false;
}

// server= in the tile's netiso.ini, else the console's server (PluginServer),
// as the launcher finds it.
static bool FindServer(DWORD& address,int& port) {
    char value[64];
    if(IniValue(Ini,"server",value,sizeof(value))) {
        if(ParseServer(value,address,port)) return true;
        Note("server=%s in %s is not an IPv4 address.",value,IniName); return false;
    }
    char from[MAX_PATH+48];
    bool found=PluginServer(address,port,from,sizeof(from));
    Note(found ? "Server from %s." : "No server: %s.",from);
    return found;
}
// Whether the NetISO server answers, asked before anything touches the disc
// drive or the NetISO drive. For a minute or two after boot the console can't
// reach it, and a tile started then froze Aurora for 14 s on the NetISO drive
// and killed the Guide without mounting anything (seen on the console).
// Uses Aurora's own network, which its FTP server runs on.
enum ServerState { ServerUnknown, ServerUp, ServerDown };
static ServerState CheckServer(char* where,size_t capacity) {
    DWORD address=0; int port=nia::IsvrPort;
    if(!FindServer(address,port)) { Note("Not checking the server."); return ServerUnknown; }
    nia::AddressText(address,where,capacity);
    WSADATA wsa;
    if(WSAStartup(MAKEWORD(2,2),&wsa)) { Note("Aurora's network isn't started; not checking the server."); return ServerUnknown; }
    ServerState state=ServerUnknown;
    SOCKET probe=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if(probe==INVALID_SOCKET) Note("No socket from Aurora's network (%d); not checking the server.",WSAGetLastError());
    else {
        closesocket(probe);
        nia::IsvrClient client(3);
        XNADDR own={0};
        DWORD status=XNetGetTitleXnAddr(&own);
        bool up=client.Connect(address,port,2) && client.Ping(AdapterToken(status,own));
        if(up) Note("The server answers."); else Note("The server doesn't answer: %s",client.Error());
        client.Close();
        state=up ? ServerUp : ServerDown;
    }
    WSACleanup();
    return state;
}

// ---- NetDisc360's own disc drive ----

// Mounts iso with this plugin's own drive (disc.cpp) and waits until the
// drive has done it: its netdisc::Result, or ResultNone if the drive is off
// or didn't finish in a minute (it waits up to 30 s for the network).
// address 0 is the server the drive uses now.
static DWORD DriveMount(const char* iso,DWORD address,int port) {
    DWORD ticket=disc::Mount(address,port,iso);
    if(!ticket) return netdisc::ResultNone;
    DWORD result=netdisc::ResultNone;
    for(DWORD start=GetTickCount();GetTickCount()-start<60000;Sleep(100))
        if(disc::Finished(ticket,result)) return result;
    return netdisc::ResultNone;
}
static const char* DriveResultText(DWORD result) {
    switch(result) {
    case netdisc::ResultMounted: return "mounted";
    case netdisc::ResultEjected: return "ejected";
    case netdisc::ResultNoNetwork: return "the console's network didn't come up";
    case netdisc::ResultNoServer: return "the server didn't answer";
    case netdisc::ResultNotOnServer: return "the server doesn't have it";
    case netdisc::ResultNotADisc: return "the server sent an empty disc";
    case netdisc::ResultLost: return "the server went away";
    default: return "the drive didn't finish";
    }
}

// What the plugin made of a tile.
enum Outcome {
    Started,    // the disc is the game; start it
    Fallback,   // couldn't mount; let the tile's launcher try
    Cancelled   // back to Aurora, starting nothing
};

static Outcome MountSteps(const Settings& settings) {
    bool game=DiscIsGame(settings);
    Note(game ? "The game is already mounted." : "The disc isn't the game.");
    if(game) return Started;
    if(disc::Active()) {
        DWORD address=0; int port=nia::IsvrPort;
        FindServer(address,port);
        DWORD result=DriveMount(settings.iso,address,port);
        Note("NetDisc360's drive: %s.",DriveResultText(result));
        if(result!=netdisc::ResultMounted) {
            Tell(result==netdisc::ResultNotOnServer ? "NetDisc360: the server doesn't list this game." : "NetDisc360 couldn't mount this game.");
            return Fallback;
        }
    } else {
        if(!GetModuleHandle("NetISO.xex")) Note("NetISO.xex isn't loaded.");
        char folder[MAX_PATH],isoFolder[MAX_PATH];
        bool found=FindMountFolder(settings,folder,sizeof(folder),isoFolder);
        if(!found) { Tell("NetDisc360: the server doesn't list this game. Is it running?"); return Fallback; }
        LONG skipped=UnloadsSkipped;
        if(!ListMountFolder(folder)) { Tell("NetDisc360 couldn't mount this game."); return Fallback; }
        Note("NetISO's unload calls skipped during the mount: %ld.",UnloadsSkipped-skipped);
    }
    Sleep(QuietMs);
    for(int waited=QuietMs;waited<QuietMs+MountWaitMs;waited+=PollMs) {
        if(DiscIsGame(settings)) { Note("The disc is the game %d ms after the mount.",waited); return Started; }
        Sleep(PollMs);
    }
    DWORD titleId=0,mediaId=0;
    if(DiscIds(titleId,mediaId)) Note("The disc is still %08X/%08X after %d ms.",titleId,mediaId,QuietMs+MountWaitMs);
    else Note("No readable disc after %d ms.",QuietMs+MountWaitMs);
    Tell("NetDisc360: the game didn't show up in the drive.");
    return Fallback;
}

static Outcome Mount(const Settings& settings) {
    char where[16]="";
    if(CheckServer(where,sizeof(where))==ServerDown) {
        static char text[96];
        sprintf_s(text,"NetDisc360 server %s isn't answering. Try again in a minute.",where);
        Tell(text);
        return Cancelled;
    }
    return MountSteps(settings);
}

// ---- NetISO's read size and receive buffer ----

// With NetISO.xex loaded: read_kb and rcv_kb in NetDisc360.ini (TuningValue).
// NetISO.xex 1.0 splits every disc read into 4 KB requests and sends the next
// only when the last one's data is in (its read loop at 0x911050cc, read from
// the binary). Each request costs a round trip, about 0.6 ms through a USB
// adapter, so games loaded at about 7 MB/s however fast the link was (seen on
// the console). It receives straight into the caller's buffer, so a bigger
// limit only means fewer requests; NetDisc serves up to 16 MB in one.
// read_kb= sets the limit: 4 (NetISO's own), 16, 64, 256 or 1024.
static DWORD* const ReadLimit=(DWORD*)0x911050e0;
// cmplwi cr6,r4,0x1000; blt cr6,+8; li r4,0x1000; bl ReadData
static const DWORD ReadLimitCode[4]={0x2B041000,0x41980008,0x38801000,0x4BFFE52D};
static const int DefaultReadKb=64;
static char ReadLimitNote[160];
// Set once at start-up, before NetISO has a disc to read, since the three
// instructions can't change at once under a read in progress; and left set
// when this plugin unloads, since they don't lead into it.
static void PatchReadLimit() {
    char value[16];
    const char* from=TuningValue("read_kb",value,sizeof(value));
    int kb=from ? atoi(value) : DefaultReadKb;
    if(!from) from="default";
    if(kb!=4 && kb!=16 && kb!=64 && kb!=256 && kb!=1024) {
        sprintf_s(ReadLimitNote,"read_kb=%d in %s isn't 4, 16, 64, 256 or 1024, so 4 KB per request (NetISO's own)",kb,from);
        return;
    }
    HANDLE module=NULL;
    if(XexGetModuleHandle("NetISO.xex",&module)<0) { strcpy_s(ReadLimitNote,"4 KB per request; NetISO.xex wasn't loaded before this plugin"); return; }
    if(!MmIsAddressValid(ReadLimit) || memcmp(ReadLimit,ReadLimitCode,sizeof(ReadLimitCode))) {
        strcpy_s(ReadLimitNote,"left alone; NetISO's read loop isn't 1.0's"); return;
    }
    if(kb==4) { sprintf_s(ReadLimitNote,"4 KB per request, NetISO's own (%s)",from); return; }
    DWORD bytes=DWORD(kb)*1024,shift=0;
    while((1u<<shift)<bytes) ++shift;
    // srwi. r0,r4,shift; beq +8; li or lis r4,bytes
    ReadLimit[0]=0x5480003F|((32-shift)<<11)|(shift<<6);
    ReadLimit[1]=0x41820008;
    ReadLimit[2]=bytes<0x8000 ? 0x38800000|bytes : 0x3C800000|(bytes>>16);
    FlushCode(ReadLimit,3*4);
    sprintf_s(ReadLimitNote,"up to %d KB per request (%s)",kb,from);
}

// Before connecting, NetISO sets only option 0x5801 on its socket, through
// NetDll_setsockopt (its helper at 0x91103000, read from the binary), so its
// receive buffer is XNet's default: 16 KB by the XDK's XNetStartupParams,
// not measured. The server can't have more than that in flight, which would
// hold a read near 16 KB per round trip, however big the request. rcv_kb=
// asks XNet for a bigger buffer on each connection NetISO makes from then on:
// 16, 32, 64, 128 or 256, 64 when left out; 0 leaves NetISO's socket as it
// was. A GTA V install through a USB adapter with 256 KB reads went from
// 18 MB/s to 27 MB/s with 64 KB (seen on the console).
static DWORD* const SocketOptionCall=(DWORD*)0x91103030;
static const DWORD SocketOptionCode=0x4800905D; // bl 0x9110c08c, NetISO's import of NetDll_setsockopt
static const DWORD* const SocketOptionThunk=(const DWORD*)0x9110c08c;
typedef int (*SetSocketOption)(DWORD caller,SOCKET s,int level,int name,const char* value,int length);
static int ReceiveBytes=0;
static volatile LONG ReceiveSets=0,ReceiveRefusals=0;
static const int DefaultReceiveKb=64;
static char ReceiveNote[160]="XNet's default";
static int SetSocketOptionHooked(DWORD caller,SOCKET s,int level,int name,const char* value,int length) {
    SetSocketOption set=(SetSocketOption)SocketOptionThunk;
    int result=set(caller,s,level,name,value,length);
    int bytes=ReceiveBytes;
    if(bytes) InterlockedIncrement(set(caller,s,SOL_SOCKET,SO_RCVBUF,(const char*)&bytes,sizeof(bytes)) ? &ReceiveRefusals : &ReceiveSets);
    return result;
}
// One word, so it can change while NetISO runs; NetISO connects only once
// the network is up, after this.
static void PatchReceiveBuffer() {
    char value[16];
    const char* from=TuningValue("rcv_kb",value,sizeof(value));
    int kb=DefaultReceiveKb;
    if(from && value[0]) kb=atoi(value); else from="default";
    if(kb==0) { sprintf_s(ReceiveNote,"XNet's default (rcv_kb=0 in %s)",from); return; }
    if(kb!=16 && kb!=32 && kb!=64 && kb!=128 && kb!=256) {
        sprintf_s(ReceiveNote,"XNet's default; rcv_kb=%d in %s isn't 16, 32, 64, 128 or 256",kb,from);
        return;
    }
    HANDLE module=NULL;
    if(XexGetModuleHandle("NetISO.xex",&module)<0) { strcpy_s(ReceiveNote,"XNet's default; NetISO.xex wasn't loaded before this plugin"); return; }
    if(!MmIsAddressValid(SocketOptionCall) || !MmIsAddressValid((void*)SocketOptionThunk) || *SocketOptionCall!=SocketOptionCode
       || (SocketOptionThunk[0]&0xFFFF0000)!=0x3D600000 || SocketOptionThunk[2]!=0x7D6903A6 || SocketOptionThunk[3]!=0x4E800420) {
        strcpy_s(ReceiveNote,"XNet's default; NetISO's socket setup isn't 1.0's"); return;
    }
    LONG distance=LONG(DWORD(SetSocketOptionHooked)-DWORD(SocketOptionCall));
    if(distance<-0x2000000 || distance>=0x2000000) { strcpy_s(ReceiveNote,"XNet's default; this plugin is out of NetISO's branch range"); return; }
    ReceiveBytes=kb*1024;
    *SocketOptionCall=0x48000001|(DWORD(distance)&0x03FFFFFC);
    FlushCode(SocketOptionCall,4);
    sprintf_s(ReceiveNote,"%d KB asked (%s)",kb,from);
}
static void UnpatchReceiveBuffer() {
    if(!ReceiveBytes) return;
    *SocketOptionCall=SocketOptionCode;
    FlushCode(SocketOptionCall,4);
    ReceiveBytes=0;
}

// The own disc drive's settings, from NetDisc360.ini (TuningValue): read_kb
// (the most asked for in one request, 64 when left out), read_depth (how
// many requests are out at once, 4), rcv_kb (the connection's receive
// buffer, 64; 0 leaves XNet's own), own_disc=0, which leaves the drive off,
// and the server it connects to at start (PluginServer).
static char DriveAbout[MAX_PATH+160];
static void StartDrive() {
    char value[16];
    disc::Settings settings;
    memset(&settings,0,sizeof(settings));
    char from[MAX_PATH+48];
    int port=nia::IsvrPort;
    if(!PluginServer(settings.address,port,from,sizeof(from))) settings.address=0;
    settings.port=port;
    sprintf_s(DriveAbout,"Plugin folder %s; the server from %s.",OwnFolder[0] ? OwnFolder : "unknown",from);
    settings.about=DriveAbout;
    settings.readBytes=DWORD(DefaultReadKb)*1024;
    if(TuningValue("read_kb",value,sizeof(value)) && atoi(value)>0) settings.readBytes=DWORD(atoi(value))*1024;
    settings.depth=4;
    if(TuningValue("read_depth",value,sizeof(value)) && atoi(value)>0) settings.depth=atoi(value);
    settings.receiveBytes=DefaultReceiveKb*1024;
    if(TuningValue("rcv_kb",value,sizeof(value)) && value[0]) settings.receiveBytes=atoi(value)*1024;
    settings.enabled=!(TuningValue("own_disc",value,sizeof(value)) && !strcmp(value,"0"));
    disc::Start(settings);
}

// ---- Disc swaps ----

// A game asks for another of its discs with XSwapDisc, xam.xex 2600 (disc
// number, a kernel event to set once that disc is in, and a third argument
// only checked for NULL; read from Nova.xex). When Aurora starts a game whose
// disc is 1 of 2 or more, it gives Nova.xex the other discs of that Title ID
// in its list, and Nova points the game's import of 2600 at its own swap: for
// a disc that is a folder it links the game's GAME: and D: to that folder. A
// tile's folder holds only its launcher, so GTA V hung at "Loading story
// mode" after its install disc asked for the play disc (seen on the console;
// that Nova did the swap is inferred). So for a game started from a tile,
// this plugin points that import at SwapDiscHooked instead, once the game is
// loaded and after Nova's change: it mounts the other disc's ISO, waits until
// the drive has it, and sets the event, as a player swapping the disc would.
// The discs are the tile folders next to the tile's own with the same Title
// ID in netiso.ini, numbered by their launcher's execution info, as Aurora
// finds them. Every other call goes on to what the import led to before.
static const DWORD SwapDiscOrdinal=2600;
static const int MaxDiscs=5;
// How long the plugin waits for a game it can hook; the game's own restarts
// on the same disc set fall within it too.
static const DWORD SwapIdleMs=120000;
typedef DWORD (*SwapDisc)(DWORD disc,void* event,void* extra);
static __declspec(naked) void SwapPreviousStub() {
    __asm {
        li r3,0x401
        li r3,0x402
        li r3,0x403
        li r3,0x404
        li r3,0x405
        li r3,0x406
        li r3,0x407
        li r3,0x408
    }
}
// The tile a launch came from, for the disc start that follows it, and the
// emulator its netiso.ini names for an original Xbox game (see Emulator).
static char TileDevice[MAX_PATH];
static struct { char folder[MAX_PATH]; DWORD titleId,at; char xefu[32]; } LastTile;
static bool TileFresh() { return LastTile.folder[0] && GetTickCount()-LastTile.at<10*60*1000; }
// The armed game: its tile folder, Title ID and discs (by number), set on
// the launching title's thread before the watcher is told; and the module
// the watcher hooked.
static volatile LONG SwapGeneration=0,SwapArmed=0,SwapBusy=0;
static DWORD SwapTitle=0;
static char SwapIsos[MaxDiscs+1][MAX_PATH];
static volatile HANDLE SwapModule=NULL;
// What each disc is to the player, for the notices: disc_role and
// disc_label in its folder's netiso.ini, from NetDisc360's disc map (see
// server/discmap.h). From a server without one, a game with an install disc
// (GTA V) has install.ini in its play disc's folder naming that disc (see
// launcher/main.cpp); any other disc is just its number.
enum DiscRole { NumberedDisc, InstallDisc, PlayDisc, ContentDisc, NextDisc, OwnDisc };
static char SwapRoles[MaxDiscs+1];
static char SwapLabels[MaxDiscs+1][64];
static char RoleOf(const char* role) {
    static const char* const names[]={"","install","play","content","next","own"};
    for(int i=1;i<int(sizeof(names)/sizeof(names[0]));++i) if(!_stricmp(role,names[i])) return char(i);
    return NumberedDisc;
}

// A drive path to a device path, for the drives tiles are on; "" for others.
static void DevicePath(const char* path,char* out,size_t capacity) {
    static const char* const drives[][2]={{"Hdd1:","\\Device\\Harddisk0\\Partition1"},{"Usb0:","\\Device\\Mass0"},
                                          {"Usb1:","\\Device\\Mass1"},{"Usb2:","\\Device\\Mass2"}};
    out[0]=0;
    if(path[0]=='\\') { strcpy_s(out,capacity,path); return; }
    for(int i=0;i<int(sizeof(drives)/sizeof(drives[0]));++i) {
        size_t length=strlen(drives[i][0]);
        if(!_strnicmp(path,drives[i][0],length)) { sprintf_s(out,capacity,"%s%s",drives[i][1],path+length); return; }
    }
}

// The swap's lines go to the netiso.log of the last tile started, through
// the kernel's file calls with its device path (a drive link made on a
// title's thread was gone by the time the game ran: "path not found", seen
// over xbdm), and to SwapTrace in memory, after a marker, for xbdm's getmem.
// The watcher runs on a system thread that has none of the CRT's per-thread
// data, so the lines are put together without the CRT's formatting: %s, %u
// (decimal) and %X (8 hex digits) only. A system thread's times carry on
// from the last title thread's clock by the tick count.
static char SwapLogDevice[MAX_PATH];
static struct {
    char marker[32]; volatile DWORD unused; volatile LONG ntStatus; volatile LONG length; char text[8192];
} SwapTrace={"NetIsoTiles disc swap trace",0,0,0,""};
static volatile LONG SwapWriting=0;
static volatile DWORD ClockMs=0,ClockTick=0;
static void TraceAdd(const char* text,LONG length) {
    LONG at=InterlockedExchangeAdd(&SwapTrace.length,length);
    if(at>=0 && at+length<LONG(sizeof(SwapTrace.text))) memcpy(SwapTrace.text+at,text,length);
}
static size_t Put(char* out,size_t at,size_t capacity,const char* text) {
    while(text && *text && at+1<capacity) out[at++]=*text++;
    out[at]=0;
    return at;
}
static size_t PutNumber(char* out,size_t at,size_t capacity,DWORD value,DWORD base,int width) {
    char digits[12]; int count=0;
    do { digits[count++]="0123456789ABCDEF"[value%base]; value/=base; } while(value && count<12);
    while(count<width && count<12) digits[count++]='0';
    while(count && at+1<capacity) out[at++]=digits[--count];
    out[at]=0;
    return at;
}
static size_t Format(char* out,size_t at,size_t capacity,const char* format,va_list args) {
    for(const char* f=format;*f && at+1<capacity;++f) {
        if(*f!='%' || !f[1]) { out[at++]=*f; continue; }
        char kind=*++f;
        if(kind=='s') { const char* text=va_arg(args,const char*); at=Put(out,at,capacity,text ? text : "(null)"); }
        else if(kind=='u') at=PutNumber(out,at,capacity,va_arg(args,DWORD),10,1);
        else if(kind=='X') at=PutNumber(out,at,capacity,va_arg(args,DWORD),16,8);
        else out[at++]=kind;
    }
    out[at]=0;
    return at;
}
// The log the swap's lines go to: folder's (a device path). On a title thread.
static void SwapLogTo(const char* folder) {
    while(InterlockedCompareExchange(&SwapWriting,1,0)) Sleep(1);
    sprintf_s(SwapLogDevice,"%s\\%s",folder,LogName);
    InterlockedExchange(&SwapWriting,0);
}
static bool SwapAppend(const char* text,DWORD length) {
    while(InterlockedCompareExchange(&SwapWriting,1,0)) Sleep(1);
    char device[MAX_PATH];
    size_t size=Put(device,0,sizeof(device),SwapLogDevice);
    LONG status=-1;
    if(size) {
        KernelString name={USHORT(size),USHORT(sizeof(device)),device};
        ObjectAttributes attributes={NULL,&name,0x40}; // OBJ_CASE_INSENSITIVE
        IoStatusBlock io={0,0}; HANDLE file=NULL;
        // GENERIC_WRITE with SYNCHRONIZE, FILE_OPEN_IF, a synchronous file.
        status=NtCreateFile(&file,0x40100000,&attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,3,0x60);
        if(status>=0) {
            LARGE_INTEGER end; end.LowPart=0xFFFFFFFF; end.HighPart=-1; // FILE_WRITE_TO_END_OF_FILE
            status=NtWriteFile(file,NULL,NULL,NULL,&io,text,length,&end);
            NtClose(file);
        }
        SwapTrace.ntStatus=status;
    }
    InterlockedExchange(&SwapWriting,0);
    return status>=0;
}
static void SwapNote(const char* format,...) {
    DWORD ms;
    if(KeGetCurrentProcessType()!=SystemProcess) {
        SYSTEMTIME t; GetLocalTime(&t);
        ms=((t.wHour*60+t.wMinute)*60+t.wSecond)*1000+t.wMilliseconds;
        ClockTick=GetTickCount(); ClockMs=ms;
    } else ms=(ClockMs+(GetTickCount()-ClockTick))%86400000;
    char line[512];
    size_t at=PutNumber(line,0,sizeof(line),ms/3600000,10,2);
    at=Put(line,at,sizeof(line),":"); at=PutNumber(line,at,sizeof(line),ms/60000%60,10,2);
    at=Put(line,at,sizeof(line),":"); at=PutNumber(line,at,sizeof(line),ms/1000%60,10,2);
    at=Put(line,at,sizeof(line),"."); at=PutNumber(line,at,sizeof(line),ms%1000,10,3);
    at=Put(line,at,sizeof(line)," ");
    va_list args; va_start(args,format);
    at=Format(line,at,sizeof(line)-2,format,args);
    va_end(args);
    at=Put(line,at,sizeof(line),"\r\n");
    TraceAdd(line,LONG(at));
    if(!SwapAppend(line,DWORD(at))) {
        char failed[64];
        size_t n=Put(failed,0,sizeof(failed),"  (not in the log: status ");
        n=PutNumber(failed,n,sizeof(failed),DWORD(SwapTrace.ntStatus),16,8);
        n=Put(failed,n,sizeof(failed),")\r\n");
        TraceAdd(failed,LONG(n));
    }
}

// The data of an XEX header field (an offset from the header), or NULL.
static const BYTE* XexField(const BYTE* header,DWORD size,DWORD key) {
    if(!header || size<24 || memcmp(header,"XEX2",4)) return NULL;
    const DWORD* words=(const DWORD*)header;
    for(DWORD i=0;i<words[5] && i<64 && 24+i*8+8<=size;++i)
        if(words[6+i*2]==key) return words[7+i*2]<size ? header+words[7+i*2] : NULL;
    return NULL;
}

// The tile's disc set, found on Aurora's thread when the tile starts, the
// way Aurora reads its folders: Win32 calls on the tile's drive path. (The
// kernel's listing of \Device\Harddisk0\Partition1\NetISO on the launching
// title's thread found no disc of GTA V; seen in the trace.) The discs are
// the tile folders next to the tile's own with the same Title ID in
// netiso.ini, numbered by their launcher's execution info, as Aurora finds
// them. Each step goes to the tile's log.
static DWORD DiscHeader[1024]; // 4 KB: the XEX header's field directory.
static DWORD PreparedTile=0;
static int PreparedDiscs=0,PreparedDisc=0; // The set's discs found, and the tile's own.
// The disc number in an XEX's execution info, and how many discs the set
// has; 0 without one, -1 if the file can't be read. The directory is at the
// start, but the field itself can be further in: the launchers' is at
// 0x1490 of a 0x3000-byte header (seen on GTA V's tiles), so it's read
// where the directory points.
static int DiscOfXex(const char* path,int* discs=NULL) {
    HANDLE file=CreateFile(path,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
    if(file==INVALID_HANDLE_VALUE) return -1;
    DWORD done=0,at=0;
    if(ReadFile(file,DiscHeader,sizeof(DiscHeader),&done,NULL) && done>=24 && !memcmp(DiscHeader,"XEX2",4)) {
        DWORD headerSize=DiscHeader[2];
        for(DWORD i=0;i<DiscHeader[5] && 24+i*8+8<=done;++i)
            if(DiscHeader[6+i*2]==0x40006) { at=DiscHeader[7+i*2]; break; }
        if(at<24 || at+24>headerSize) at=0;
    }
    BYTE info[24]; DWORD got=0;
    bool read=at && SetFilePointer(file,LONG(at),NULL,FILE_BEGIN)==at && ReadFile(file,info,sizeof(info),&got,NULL) && got==sizeof(info);
    CloseHandle(file);
    if(!read) return 0;
    if(discs) *discs=info[19];
    return info[18];
}
static void PrepareDiscs(const Settings& settings) {
    PreparedTile=0; PreparedDiscs=0; PreparedDisc=0;
    char path[MAX_PATH]; sprintf_s(path,"%s\\%s",Folder,GameXex);
    int discs=0,disc=DiscOfXex(path,&discs);
    if(disc<=0) { Note("Disc swaps: no disc number in %s (%d).",path,disc); return; }
    if(discs<2) return;
    Note("Disc swaps: this tile is disc %d of %d.",disc,discs);
    char parent[MAX_PATH]; strcpy_s(parent,Folder);
    char* cut=strrchr(parent,'\\');
    if(!cut) { Note("Disc swaps: no folder above %s to find the other discs in.",Folder); return; }
    *cut=0;
    char pattern[MAX_PATH]; sprintf_s(pattern,"%s\\*",parent);
    WIN32_FIND_DATA found;
    HANDLE find=FindFirstFile(pattern,&found);
    if(find==INVALID_HANDLE_VALUE) { Note("Disc swaps: can't list %s (%lu).",parent,GetLastError()); return; }
    InterlockedExchange(&SwapArmed,0); // A game armed before keeps nothing of these.
    memset(SwapIsos,0,sizeof(SwapIsos));
    memset(SwapRoles,0,sizeof(SwapRoles));
    memset(SwapLabels,0,sizeof(SwapLabels));
    char installIso[MAX_PATH]="";
    bool mapped=false;
    int folders=0,count=0;
    do {
        if(!(found.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)) continue;
        ++folders;
        char text[512]; Settings other;
        sprintf_s(path,"%s\\%s\\%s",parent,found.cFileName,IniName);
        if(!ReadText(path,text,sizeof(text)) || !ReadSettings(text,other) || other.titleId!=settings.titleId) continue;
        sprintf_s(path,"%s\\%s\\%s",parent,found.cFileName,GameXex);
        int number=DiscOfXex(path);
        if(number<1 || number>MaxDiscs) { Note("Disc swaps: %s has no disc number (%d).",path,number); continue; }
        if(SwapIsos[number][0]) { Note("Disc swaps: disc %d is both %s and %s; using %s.",number,SwapIsos[number],other.iso,SwapIsos[number]); continue; }
        strcpy_s(SwapIsos[number],other.iso);
        ++count;
        Note("Disc swaps: disc %d is %s (%s).",number,other.iso,found.cFileName);
        char role[16];
        if(IniValue(text,"disc_role",role,sizeof(role)) && role[0]) {
            mapped=true;
            SwapRoles[number]=RoleOf(role);
            if(!IniValue(text,"disc_label",SwapLabels[number],sizeof(SwapLabels[number]))) SwapLabels[number][0]=0;
            Note("Disc swaps: disc %d is %s%s%s%s.",number,role,SwapLabels[number][0] ? " (" : "",SwapLabels[number],SwapLabels[number][0] ? ")" : "");
            continue;
        }
        char install[MAX_PATH];
        sprintf_s(path,"%s\\%s\\%s",parent,found.cFileName,InstallName);
        if(ReadText(path,text,sizeof(text)) && IniValue(text,"install_iso",install,sizeof(install)) && install[0]) {
            SwapRoles[number]=PlayDisc; strcpy_s(installIso,install);
        }
    } while(FindNextFile(find,&found));
    FindClose(find);
    for(int n=1;n<=MaxDiscs && installIso[0] && !mapped;++n)
        if(SwapIsos[n][0] && !_stricmp(SwapIsos[n],installIso)) { SwapRoles[n]=InstallDisc; Note("Disc swaps: disc %d is the install disc.",n); }
    Note("Disc swaps: %d of the %d discs found among %d folders in %s.",count,discs,folders,parent);
    PreparedDiscs=count; PreparedDisc=disc; PreparedTile=LastTile.at;
}

// Where a 16-byte thunk jumps: lis rN,high; ori or addi rN,rN,low; mtctr rN;
// bctr (as xam's loader, Nova and WriteJump write them), or a branch at its
// start. 0 if it's neither.
static DWORD JumpTarget(const DWORD* thunk) {
    DWORD first=thunk[0];
    if((first>>26)==18 && (first&3)==0) return BranchTarget(first,thunk);
    DWORD reg=(first>>21)&31,second=thunk[1];
    if((first>>26)!=15 || ((first>>16)&31)!=0) return 0; // lis rN (addis rN,0)
    if(((second>>21)&31)!=reg || ((second>>16)&31)!=reg) return 0;
    if(thunk[2]!=(0x7C0903A6|(reg<<21)) || thunk[3]!=Bctr) return 0; // mtctr rN; bctr
    DWORD high=(first&0xFFFF)<<16,low=second&0xFFFF;
    if((second>>26)==24) return high|low; // ori
    if((second>>26)==14) return high+DWORD(int(short(low))); // addi
    return 0;
}

// The running title's module comes from xboxkrnl's XexExecutableModuleHandle
// (export 403, a pointer to its loader entry): XexGetModuleHandle doesn't
// find a game's default.xex from the watcher's system thread (seen with
// GTA V). Both addresses are looked up when the plugin starts.
static const DWORD ExecutableModuleOrdinal=403;
static HANDLE* ExecutableModule=NULL;
static void* SwapDiscExport=NULL;
static void FindSwapExports() {
    HANDLE kernel=NULL,xam=NULL; void* address=NULL;
    if(XexGetModuleHandle("xboxkrnl.exe",&kernel)>=0 && XexGetProcedureAddress(kernel,ExecutableModuleOrdinal,&address)>=0) ExecutableModule=(HANDLE*)address;
    if(XexGetModuleHandle("xam.xex",&xam)>=0 && XexGetProcedureAddress(xam,SwapDiscOrdinal,&address)>=0) SwapDiscExport=address;
}
static HANDLE TitleModule() {
    if(!ExecutableModule || !MmIsAddressValid(ExecutableModule)) return NULL;
    HANDLE module=*ExecutableModule;
    return module && MmIsAddressValid(module) ? module : NULL;
}
// The game's import of XSwapDisc: the thunk after the import record that xam
// resolved to the export, in the import libraries of the running title, if
// it is SwapTitle. NULL if there is none (yet); what was found is in seen,
// for the log.
// Nova puts its own XSwapDisc in both the import's slot and its thunk, so
// once it has, the slot no longer holds xam's export. Its function is known
// by how it starts (read from the NetISO kit's Nova.xex): mflr r12; bl
// __savegprlr; stwu r1,-0x90(r1); mr r31,r3; mr r30,r4; mr r29,r5.
static bool NovaSwapDisc(DWORD address) {
    static const DWORD start[6]={0x7D8802A6,0,0x9421FF70,0x7C7F1B78,0x7C9E2378,0x7CBD2B78};
    const DWORD* code=(const DWORD*)address;
    if(address<0x90000000 || !MmIsAddressValid((void*)code) || !MmIsAddressValid((void*)(code+5))) return false;
    if((code[1]>>26)!=18 || (code[1]&3)!=1) return false; // bl
    for(int i=0;i<6;++i) if(i!=1 && code[i]!=start[i]) return false;
    return true;
}
enum SwapLook { NoGame, NoExport, NoHeader, OtherTitle, NoImports, NoImport, BadThunk, Found };
static DWORD* SwapThunk(HANDLE& module,SwapLook& seen,DWORD& detail) {
    void* target=SwapDiscExport;
    detail=0;
    seen=NoGame;
    module=TitleModule();
    if(!module) return NULL;
    seen=NoExport;
    if(!target) return NULL;
    // The module handle is its loader entry; the XEX header is at 0x58 (read from Nova.xex).
    seen=NoHeader;
    const BYTE* const* headerAt=(const BYTE* const*)((const BYTE*)module+0x58);
    if(!MmIsAddressValid((void*)headerAt) || !MmIsAddressValid((void*)*headerAt)) return NULL;
    const BYTE* header=*headerAt;
    const DWORD headerSize=0x10000;
    const BYTE* info=XexField(header,headerSize,0x40006);
    if(!info || !MmIsAddressValid((void*)info)) return NULL;
    detail=((const DWORD*)info)[3];
    seen=OtherTitle;
    if(detail!=SwapTitle) return NULL;
    seen=NoImports;
    const BYTE* imports=XexField(header,headerSize,0x103FF);
    if(!imports || !MmIsAddressValid((void*)imports)) return NULL;
    const DWORD* top=(const DWORD*)imports; // size, string table size, library count
    const BYTE* library=imports+12+top[1];
    seen=NoImport;
    detail=top[2];
    for(DWORD l=0;l<top[2] && l<32;++l) {
        if(!MmIsAddressValid((void*)library)) return NULL;
        // size, digest[20], id, version, minimum version, name index (16 bits), record count (16 bits), records
        DWORD size=*(const DWORD*)library,records=*(const WORD*)(library+38);
        const DWORD* record=(const DWORD*)(library+40);
        for(DWORD r=0;r+1<records;++r) {
            const DWORD* slot=(const DWORD*)record[r];
            if(!MmIsAddressValid((void*)slot) || (*slot!=DWORD(target) && !NovaSwapDisc(*slot))) continue;
            DWORD* thunk=(DWORD*)record[r+1];
            seen=BadThunk; detail=DWORD(thunk);
            if(!MmIsAddressValid(thunk) || !MmIsAddressValid(thunk+3) || !JumpTarget(thunk)) return NULL;
            seen=Found;
            return thunk;
        }
        if(size<40) return NULL;
        library+=size;
    }
    return NULL;
}

// What GTA V's call of XSwapDisc expects (read from its install disc): 0 and
// its event set once the disc is in, or ERROR_INVALID_PARAMETER for "no
// swap", which it handles itself; any other value traps.
//
// NetISO's mount opens and closes the tray, as changing the disc by hand
// does, and a tray opened under a running title sends the console to the
// dashboard (swap9: the game asked for disc 2, the mount went out, and 0.1 s
// later the console started Aurora). So the swap goes through xam's own
// XSwapDisc, which lets the title through a disc change: it shows "insert
// disc 2", the mount opens and closes the tray with disc 2 in, and xam sets
// the game's event when it sees the disc the game asked for. If xam hasn't
// after SwapSignalMs with the disc in, the plugin sets it.
static const DWORD SwapRefused=ERROR_INVALID_PARAMETER,SwapSignalMs=15000;
static struct { DWORD disc; void* event; } SwapRequest;
static volatile DWORD SwapStartedAt=0; // See SwapRestart.
static DWORD DiscNumber() {
    DWORD titleId=0,mediaId=0; int disc=0;
    return DiscIds(titleId,mediaId,&disc) && titleId==SwapTitle ? DWORD(disc) : 0;
}
// Whether an event is set: its dispatcher header's signal state.
static bool EventSet(void* event) { return ((volatile LONG*)event)[1]!=0; }
static bool GameRuns(void* event) { return SwapModule && TitleModule()==SwapModule && MmIsAddressValid(event); }
// A disc as the notices name it, where its role says more than its number:
// "the play disc", "the install disc", its own name ("Undead Nightmare"),
// else "disc 2 of 3".
static void DiscName(DWORD disc,char* text,size_t capacity) {
    char role=disc<=DWORD(MaxDiscs) ? SwapRoles[disc] : NumberedDisc;
    const char* label=disc<=DWORD(MaxDiscs) ? SwapLabels[disc] : "";
    // Cut short rather than failing: a failed strcpy_s or sprintf_s ends the game.
    if(role==PlayDisc) _snprintf_s(text,capacity,_TRUNCATE,"the play disc");
    else if(role==InstallDisc) _snprintf_s(text,capacity,_TRUNCATE,"the install disc");
    else if(role==ContentDisc) _snprintf_s(text,capacity,_TRUNCATE,"the %s disc",label[0] ? label : "content");
    else if(label[0]) _snprintf_s(text,capacity,_TRUNCATE,"%s",label);
    else _snprintf_s(text,capacity,_TRUNCATE,"disc %lu of %d",disc,PreparedDiscs);
}
// Puts the disc the game asked for in the drive, on a thread of the game's,
// so NetISO's unload call is skipped (see UnloadHooked).
static DWORD WINAPI SwapThread(void*) {
    DWORD disc=SwapRequest.disc; void* event=SwapRequest.event;
    char name[96]; DiscName(disc,name,sizeof(name)); // Room for "the <63-character disc_label> disc".
    static char text[160]; _snprintf_s(text,sizeof(text),_TRUNCATE,"NetDisc360: inserting %s",name); Show(text);
    Sleep(PollMs); // xam's swap is under way before the tray moves.
    bool in=false;
    Settings settings; memset(&settings,0,sizeof(settings));
    strcpy_s(settings.iso,SwapIsos[disc]); settings.titleId=SwapTitle;
    char folder[MAX_PATH],isoFolder[MAX_PATH];
    DWORD result=netdisc::ResultMounted;
    // The drive keeps to the server of the disc in it.
    if(disc::Active() && (result=DriveMount(settings.iso,0,0))!=netdisc::ResultMounted)
        SwapNote("NetDisc360's drive couldn't mount %s: %s.",settings.iso,DriveResultText(result));
    else if(!disc::Active() && !FindMountFolder(settings,folder,sizeof(folder),isoFolder)) SwapNote("The server doesn't list %s.",settings.iso);
    else if(!disc::Active() && !ListMountFolder(folder)) SwapNote("Can't open %s.",folder);
    else {
        for(int waited=0;!in && waited<QuietMs+MountWaitMs;waited+=PollMs) {
            in=DiscNumber()==disc;
            if(in) SwapNote("Disc %u is in the drive %u ms after the mount.",disc,DWORD(waited)); else Sleep(PollMs);
        }
        if(!in) SwapNote("Disc %u didn't show up in the drive.",disc);
    }
    if(!in) { _snprintf_s(text,sizeof(text),_TRUNCATE,"NetDisc360 couldn't insert %s",name); Show(text); }
    else {
        // The event lives in the game; if the game has ended, it's gone.
        DWORD waited=0;
        for(;GameRuns(event) && !EventSet(event) && waited<SwapSignalMs;waited+=PollMs) Sleep(PollMs);
        if(!GameRuns(event)) SwapNote("The game ended during the swap.");
        else if(EventSet(event)) SwapNote("xam told the game disc %u is in, %u ms after it was.",disc,waited);
        else { KeSetEvent(event,1,FALSE); SwapNote("xam didn't tell the game in %u s; told it disc %u is in.",SwapSignalMs/1000,disc); }
    }
    InterlockedExchange(&SwapBusy,0);
    return 0;
}
static DWORD SwapDiscHooked(DWORD disc,void* event,void* extra) {
    DWORD number=disc&0xFF;
    HANDLE module=NULL;
    if((module=TitleModule())==NULL || module!=SwapModule) {
        SwapNote("The game asks for disc %u (%X, %X, %X), but it isn't this tile's game; handing it on.",number,disc,DWORD(event),DWORD(extra));
        return ((SwapDisc)(void*)SwapPreviousStub)(disc,event,extra);
    }
    // Nova's handler can't put in a disc from the server, so a tile's game
    // never goes there.
    if(number<1 || number>DWORD(MaxDiscs) || !SwapIsos[number][0] || !event || !extra) {
        SwapNote("The game asks for disc %u (%X, %X, %X), which this tile has no folder for; told it there's no swap.",number,disc,DWORD(event),DWORD(extra));
        // The game's thread: no CRT here (see SwapNote).
        char text[64]; size_t at=Put(text,0,sizeof(text),"NetDisc360 has no tile for disc ");
        at=PutNumber(text,at,sizeof(text),number,10,1); Put(text,at,sizeof(text)," of this game");
        Show(text);
        return SwapRefused;
    }
    if(InterlockedCompareExchange(&SwapBusy,1,0)) { SwapNote("The game asks for disc %u during a swap; told it there's no swap.",number); return SwapRefused; }
    SwapNote("The game asks for disc %u, %s.",number,SwapIsos[number]);
    DWORD result=((SwapDisc)SwapDiscExport)(disc,event,extra);
    if(result) {
        InterlockedExchange(&SwapBusy,0);
        SwapNote("xam's disc swap answered %X; told the game there's no swap.",result);
        return SwapRefused;
    }
    SwapRequest.disc=number; SwapRequest.event=event;
    SwapStartedAt=GetTickCount();
    // CreateThread, for a title thread with the CRT's thread data.
    DWORD id=0;
    HANDLE thread=CreateThread(NULL,0x10000,SwapThread,NULL,0,&id);
    if(thread) CloseHandle(thread);
    else {
        InterlockedExchange(&SwapBusy,0);
        SwapNote("No thread to put disc %u in; xam's \"insert disc\" stays up.",number);
    }
    return 0;
}

// The watcher: one system thread, started with the plugin, that puts System
// Link's function in xam's export table once Nova's is there (WatchLink), and
// keeps the armed game's XSwapDisc import pointed at SwapDiscHooked while a game of
// that Title ID runs, also after Nova changes it on a restart. (Watchers
// created during the launch, as the first builds did, were parked in the
// kernel and never ran; seen over xbdm.) ArmSwap gives it a new generation;
// it stops watching after SwapIdleMs without the game. Each change in what it
// finds is logged. No CRT calls here (see SwapNote).
//
// It shows no notices: queued from this system thread, they never appeared,
// neither 2 s into GTA V (swap11) nor 12 s in (swap12), while the swap's
// notices from the game's own threads did. ArmSwap shows "ready" instead.
static volatile LONG WatcherLoops=0,WatcherStop=0;
static HANDLE Watcher=NULL;
static void WatchLink(),NoteLinkProgress(); // System Link, below
// A game that quits goes back to Aurora or the Xbox home, and its disc
// would stay in the drive until the next mount: so the next start, or a
// disc entry, would find it there. Once a game has started from the drive's
// disc (a tile's, one mounted from Aurora, or an original Xbox one in the
// emulator), going home ejects it (EjectAfterGame); not before, so a disc
// mounted from Aurora stays in until it's played. The eject waits until the
// game has gone and Aurora or the Xbox home runs (the tray going out under a
// running game is the console's cue to end it), and it's this watcher's:
// threads created in a launch hook are parked and never run. A mount
// meanwhile (another start) gives a new ticket, and that disc stays.
static volatile LONG PlayedFromDisc=0,EjectTicket=0;
static volatile DWORD EjectAt=0;
static const DWORD EjectDelayMs=4000;
static void WatchEject() {
    if(!EjectTicket || LONG(GetTickCount()-EjectAt)<0) return;
    DWORD ticket=DWORD(InterlockedExchange(&EjectTicket,0));
    netdisc::Status status;
    disc::GetStatus(status);
    if(!ticket || PlayedFromDisc || status.state!=netdisc::StateMounted || status.ticket!=ticket) return;
    SwapNote("Ejecting the drive's disc (ticket %u): its game has quit.",ticket);
    disc::Eject();
}
static DWORD WINAPI SwapWatch(void*) {
    LONG watching=0; DWORD seenAt=0,lastDetail=1; SwapLook last=Found;
    while(!WatcherStop) {
        InterlockedIncrement(&WatcherLoops);
        WatchLink();
        NoteLinkProgress();
        WatchEject();
        if(!SwapArmed) { Sleep(500); continue; }
        LONG generation=SwapGeneration;
        if(generation!=watching) {
            watching=generation; seenAt=GetTickCount(); last=Found; lastDetail=1;
            SwapNote("Disc swaps: watching for Title ID %X.",SwapTitle);
        }
        HANDLE module=NULL; SwapLook seen; DWORD detail;
        DWORD* thunk=SwapThunk(module,seen,detail);
        if(seen!=last || detail!=lastDetail) {
            switch(seen) {
            case NoGame: SwapNote("Disc swaps: no title running (%X).",DWORD(ExecutableModule)); break;
            case NoExport: SwapNote("Disc swaps: xam's export %u wasn't found when the plugin started.",SwapDiscOrdinal); break;
            case NoHeader: SwapNote("Disc swaps: the title (%X) has no XEX header in memory.",DWORD(module)); break;
            case OtherTitle: SwapNote("Disc swaps: the title (%X) is Title ID %X.",DWORD(module),detail); break;
            case NoImports: SwapNote("Disc swaps: the title (%X) has no import libraries.",DWORD(module)); break;
            case NoImport: SwapNote("Disc swaps: the title (%X), %u import libraries, doesn't import XSwapDisc.",DWORD(module),detail); break;
            case BadThunk: {
                const DWORD* at=(const DWORD*)detail;
                if(MmIsAddressValid((void*)at) && MmIsAddressValid((void*)(at+3)))
                    SwapNote("Disc swaps: the game's XSwapDisc import at %X reads %X %X %X %X, not a jump.",detail,at[0],at[1],at[2],at[3]);
                else SwapNote("Disc swaps: the game's XSwapDisc import at %X can't be read.",detail);
                break;
            }
            case Found: break;
            }
            last=seen; lastDetail=detail;
        }
        if(thunk) {
            seenAt=GetTickCount();
            DWORD to=JumpTarget(thunk);
            if(to!=DWORD(SwapDiscHooked)) {
                WriteJump((DWORD*)SwapPreviousStub,to);
                FlushCode((void*)SwapPreviousStub,4*4);
                SwapModule=module;
                WriteJump(thunk,DWORD(SwapDiscHooked));
                FlushCode(thunk,4*4);
                SwapNote("Disc swaps: the game's (import at %X, module %X) come here now; they went to %X, %s.",
                         DWORD(thunk),DWORD(module),to,to==DWORD(SwapDiscExport) ? "xam" : "another plugin (Nova's, from Aurora)");
            }
        } else if(seen!=OtherTitle && seen!=NoImport && GetTickCount()-seenAt>SwapIdleMs) {
            SwapNote("Disc swaps: no game of this Title ID for %u s; not watching any more.",SwapIdleMs/1000);
            InterlockedExchange(&SwapArmed,0);
        } else if(GetTickCount()-seenAt>SwapIdleMs*5) {
            SwapNote("Disc swaps: still no XSwapDisc import to take after %u s; not watching any more.",SwapIdleMs*5/1000);
            InterlockedExchange(&SwapArmed,0);
        }
        Sleep(thunk ? 1000 : 250);
    }
    return 0;
}
static void StartWatcher() {
    DWORD id=0;
    if(ExCreateThread(&Watcher,0x10000,&id,NULL,SwapWatch,NULL,SystemThread)<0) Watcher=NULL;
}
static void StopWatcher() {
    if(!Watcher) return;
    InterlockedExchange(&WatcherStop,1);
    WaitForSingleObject(Watcher,3000);
    CloseHandle(Watcher);
    Watcher=NULL;
}

// Called when a disc is started: if a tile was started just before, watch
// for its game.
static bool DiscStart(const char* path,const char* mountPath) {
    if(!path) return false;
    if(!_stricmp(path,AuroraDiscXex) || !_stricmp(path,"XLNI_DET_MEDIA") || !_stricmp(path,DiscXex)) return true;
    return mountPath && !_stricmp(mountPath,DiscDevice) && !_stricmp(path,GameXex);
}
// On the launching title's thread: finds the discs of the tile just
// started and hands them to the watcher. Once per start: XamLoaderLaunchTitle
// goes on through XamLoaderLaunchTitleEx, so both hooks see it (seen in the
// trace).
static DWORD ArmedTile=0,ArmedAt=0;
static void ArmSwap() {
    // A disc start ends the running title: a swap thread of its dies with it
    // and never clears SwapBusy, which would refuse every later swap.
    InterlockedExchange(&SwapBusy,0);
    if(!TileFresh()) return;
    if(ArmedTile==LastTile.at && GetTickCount()-ArmedAt<10000) return;
    ArmedTile=LastTile.at; ArmedAt=GetTickCount();
    InterlockedExchange(&SwapArmed,0);
    if(PreparedTile!=LastTile.at) return; // A single disc.
    int discs=PreparedDiscs;
    if(discs<2) { SwapNote("Disc swaps: %u disc(s) of this game found, nothing to swap.",DWORD(discs)); return; }
    SwapTitle=LastTile.titleId; SwapModule=NULL;
    if(!Watcher) { SwapNote("Disc swaps: the watcher didn't start with the plugin, so no swaps."); return; }
    __sync(); // The discs before the generation, for the watcher.
    InterlockedIncrement(&SwapGeneration);
    InterlockedExchange(&SwapArmed,1);
    SwapNote("Disc swaps: on for this start (the watcher has looked %u times since the plugin started).",DWORD(WatcherLoops));
    // On the launching title's thread, where notices show (see SwapWatch).
    // Only for a disc whose game will ask for another: an install disc's asks
    // for the play disc when the install is done, and a game that goes on
    // from disc to disc asks for the next. Discs that are games of their own
    // (Red Dead's disc 2 is Undead Nightmare) never ask, so they get none.
    char role=PreparedDisc>=1 && PreparedDisc<=MaxDiscs ? SwapRoles[PreparedDisc] : NumberedDisc;
    if(role==InstallDisc) Show("NetDisc360 will insert the play disc after the install");
    else if(role==NextDisc) Show("NetDisc360 will swap the discs for you");
}
// Each launch after a tile's, in that tile's log.
static void NoteLaunch(const char* path,const char* mountPath,DWORD flags,const char* what) {
    if(!TileFresh()) return;
    SwapNote("Launch %s%s%s (flags %X): %s.",mountPath ? mountPath : "",mountPath ? " " : "",path ? path : "(no path)",flags,what);
}

// ---- Original Xbox emulator ----
//
// An original Xbox disc starts the console's xbox.xex, which picks the
// emulator version from its own list of games and starts it for the disc:
// XamLoaderLaunchTitleEx("X:\xefu.xex","\Device\Cdrom0",...) for a game it
// doesn't know, xefu6.xex for Burnout 3 (seen in the logs). A tile's
// netiso.ini can name another one, xefu= (from the server's list, see
// server/xefu.h): when the emulator starts for that tile's disc, the one it
// names starts instead, from the same folder, if it's there. The files in
// HddX:\Compatibility stay as they are, but for one: xefu2019 and xefu2021a
// to c load xefutitle.xex, which the Hacked Xefu Pack has as
// xefutitle2019.xex and xefutitle2021.xex. Xefu Spoofer copies the one that
// goes with the version to xefutitle.xex, and so does this.

// The Title ID in the certificate of the disc's default.xbe (little-endian,
// at the certificate's address less the base address).
static DWORD Little32(const BYTE* p) { return DWORD(p[0])|(DWORD(p[1])<<8)|(DWORD(p[2])<<16)|(DWORD(p[3])<<24); }
static const char DiscXbe[]="\\Device\\Cdrom0\\default.xbe";
static bool XbeTitle(DWORD& titleId) {
    HANDLE file;
    if(OpenPath(DiscXbe,false,file)<0) return false;
    static BYTE header[0x120];
    BYTE cert[12];
    IoStatusBlock status={0,0}; LARGE_INTEGER offset; offset.QuadPart=0;
    LONG read=NtReadFile(file,NULL,NULL,NULL,&status,header,sizeof(header),&offset);
    bool found=false;
    if(read>=0 && status.information==sizeof(header) && !memcmp(header,"XBEH",4)) {
        DWORD base=Little32(header+0x104),certificate=Little32(header+0x118);
        offset.QuadPart=certificate-base;
        IoStatusBlock more={0,0};
        if(certificate>=base && NtReadFile(file,NULL,NULL,NULL,&more,cert,sizeof(cert),&offset)>=0 && more.information==sizeof(cert)) {
            titleId=Little32(cert+8); found=titleId!=0;
        }
    }
    NtClose(file);
    return found;
}
// The emulator's folder as a device path for the kernel's calls, found by
// opening name in it: xam's own path (X:\) through \??, or else where
// HddX:\Compatibility is (xefu.xex names it).
static const char CompatibilityDevice[]="\\Device\\Harddisk0\\SystemPartition\\Compatibility\\";
static bool EmulatorFolder(const char* folder,const char* name,char* device,size_t capacity) {
    char candidates[2][MAX_PATH];
    if(sprintf_s(candidates[0],folder[0]=='\\' ? "%s" : "\\??\\%s",folder)<0) candidates[0][0]=0;
    strcpy_s(candidates[1],CompatibilityDevice);
    for(int i=0;i<2;++i) {
        char path[MAX_PATH]; HANDLE file;
        if(!candidates[i][0] || sprintf_s(path,"%s%s",candidates[i],name)<0 || OpenPath(path,false,file)<0) continue;
        NtClose(file);
        return strcpy_s(device,capacity,candidates[i])==0;
    }
    return false;
}
// Up to TitleChunk bytes of file from at: how many (0 at the end), or -1.
// Small buffers keep the plugin's image at the size DashLaunch loads: with
// two 64 KB ones here it grew by 128 KB and didn't load at all.
static const DWORD TitleChunk=0x1000;
static BYTE TitleFrom[TitleChunk],TitleNow[TitleChunk];
static int ReadChunk(HANDLE file,BYTE* data,DWORD at) {
    IoStatusBlock status={0,0}; LARGE_INTEGER offset; offset.QuadPart=at;
    LONG read=NtReadFile(file,NULL,NULL,NULL,&status,data,TitleChunk,&offset);
    if(read==LONG(0xC0000011)) return 0; // STATUS_END_OF_FILE
    return read>=0 && status.information<=TitleChunk ? int(status.information) : -1;
}
// Whether the files at two device paths hold the same bytes.
static bool SameFile(const char* first,const char* second) {
    HANDLE one,two;
    if(OpenPath(first,false,one)<0) return false;
    if(OpenPath(second,false,two)<0) { NtClose(one); return false; }
    bool same=false;
    for(DWORD at=0;;) {
        int a=ReadChunk(one,TitleFrom,at),b=ReadChunk(two,TitleNow,at);
        if(a<0 || a!=b || memcmp(TitleFrom,TitleNow,size_t(a))) break;
        if(!a) { same=true; break; }
        at+=DWORD(a);
    }
    NtClose(one); NtClose(two);
    return same;
}
// Makes xefutitle.xex in the emulator's folder (a device path) a copy of
// from there, unless it is one already.
static bool PutTitleFile(const char* folder,const char* from) {
    char source[MAX_PATH],target[MAX_PATH];
    if(sprintf_s(source,"%s%s",folder,from)<0 || sprintf_s(target,"%sxefutitle.xex",folder)<0) return false;
    HANDLE in;
    if(OpenPath(source,false,in)<0) { SwapNote("Can't read %s.",source); return false; }
    if(SameFile(source,target)) { NtClose(in); return true; }
    KernelString name={USHORT(strlen(target)),USHORT(sizeof(target)),target};
    ObjectAttributes attributes={NULL,&name,0x40}; // OBJ_CASE_INSENSITIVE
    IoStatusBlock io={0,0}; HANDLE file=NULL;
    // GENERIC_WRITE with SYNCHRONIZE, FILE_OVERWRITE_IF, a synchronous file.
    LONG status=NtCreateFile(&file,0x40100000,&attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,0,5,0x60);
    if(status>=0) {
        for(DWORD done=0;;) {
            int size=ReadChunk(in,TitleFrom,done);
            if(size<=0) { if(size<0 || !done) status=-1; break; }
            LARGE_INTEGER at; at.QuadPart=done;
            status=NtWriteFile(file,NULL,NULL,NULL,&io,TitleFrom,DWORD(size),&at);
            if(status>=0 && io.information!=DWORD(size)) status=-1;
            if(status<0) break;
            done+=DWORD(size);
        }
        NtClose(file);
    }
    NtClose(in);
    if(status<0) { SwapNote("Can't write %s (status %08X).",target,status); return false; }
    SwapNote("Copied %s to %s, which %s loads.",from,target,LastTile.xefu);
    return true;
}
// What the emulator start for path from mountPath starts instead: the tile's
// xefu in chosen, or path itself.
static const char* Emulator(const char* path,const char* mountPath,char* chosen,size_t capacity) {
    if(!path || !mountPath || _stricmp(mountPath,DiscDevice) || !TileFresh() || !LastTile.xefu[0]) return path;
    const char* name=strrchr(path,'\\');
    if(!name || _strnicmp(name+1,"xefu",4) || !_strnicmp(name+1,"xefutitle",9)) return path;
    size_t folder=size_t(name+1-path);
    char leaf[48];
    if(folder>=MAX_PATH || folder+sizeof(leaf)>=capacity || sprintf_s(leaf,"%s.xex",LastTile.xefu)<0) return path;
    memcpy(chosen,path,folder); chosen[folder]=0;
    strcat_s(chosen,capacity,leaf);
    if(!_stricmp(chosen,path)) return path; // What the console picked.
    DWORD titleId=0;
    if(!XbeTitle(titleId) || titleId!=LastTile.titleId) {
        SwapNote("The disc isn't the tile's game (Title ID %08X), so %s starts as the console picked.",titleId,path);
        return path;
    }
    char folderPath[MAX_PATH],device[MAX_PATH]; memcpy(folderPath,path,folder); folderPath[folder]=0;
    if(!EmulatorFolder(folderPath,leaf,device,sizeof(device))) {
        SwapNote("%s isn't there, so %s starts as the console picked.",chosen,path);
        return path;
    }
    const char* title=!_strnicmp(LastTile.xefu,"xefu2019",8) ? "xefutitle2019.xex" : !_strnicmp(LastTile.xefu,"xefu2021",8) ? "xefutitle2021.xex" : NULL;
    if(title && !PutTitleFile(device,title)) { SwapNote("So %s starts as the console picked.",path); return path; }
    SwapNote("Starting %s instead of %s, as the tile's netiso.ini says.",chosen,path);
    return chosen;
}
// ---- Original Xbox System Link ----
//
// The emulator sends and receives the game's LAN frames through xam's
// NetDll_XnpEthernetInterceptSetCallbacks (109) and
// NetDll_XnpEthernetInterceptXmit (110), as slot 1 (the title). Aurora's
// Nova.xex puts its own function for each in xam's export table, for LiNK.
// Nova's 110 passes the game's frames on to xam, so they go out (seen in a
// capture on the PC). Its 109 keeps the game's callbacks to itself instead
// of passing them on, and only LiNK hands the game frames, so with LiNK off
// an original Xbox game hears nothing and no console finds another's System
// Link game (read from Nova.xex 0.7b.2; seen with Halo and Halo 2).
// With Nova not loaded, xam gets the game's callbacks and System Link works,
// but only from a copy on the console's own drive: xam then hands the game
// every frame that comes in, the game takes them all, and a disc streamed
// over the network stops arriving (the game froze about 40 s in, and xbdm's
// connection died with it; seen on both consoles).
// So, once Nova has put its function for 109 in xam's export table (when
// Aurora first starts after a boot), NetDisc360's watcher puts its own there
// in Nova's place. It has to be the watcher: xam's export table can be
// written from a system thread, as Nova does and as this plugin's hooks
// write xam, but a store from a title's thread faults (the launch hooks run
// on the title's; seen at the emulator's launch, from xbox.xex).
// For the game (slot 1) it hands xam the game's callbacks itself, on the
// game's thread (taking Nova's own callbacks off xam while the game runs, as
// xam takes one set at a time), with its own callbacks in front of both of
// the game's, which give the game only System Link frames (IPv4 from or to
// 0.0.0.1) and leave every other frame to the console, so the disc stream
// keeps coming. (With the game's first callback in front of the console's
// frames, v13d, or its second, v13c, the console froze 9 to 43 s in, as
// with Nova not loaded.) For anything else, or
// with LiNK on, it calls Nova's. Nova loads once per boot, so its own call
// to xam stays bound to xam's. xbox_link=nova (or off) in NetDisc360.ini
// leaves it all to Nova.
static const DWORD SetCallbacksOrdinal=109;
static const DWORD SlotOneCompare=0x2F030001;
// sent: xam's first callback (seen with the frames the console sends);
// received: its second, with those that come in (Nova's own second one
// takes LiNK's packets and leaves the rest, 0, and Nova hands a title the
// frames LiNK receives through the title's second; its own first calls the
// title's first). Nova registers its pair as (2, first, second, instance, 0).
typedef LONG (*SetCallbacks)(DWORD slot,void* sent,void* received,void* context,DWORD more);
// A title's callback; whatever xam passes after the frame goes on as it came.
typedef LONG (*TitleFrames)(void* context,BYTE* frame,DWORD length,DWORD r6,DWORD r7,DWORD r8,DWORD r9,DWORD r10);
typedef BYTE* (*NovaInstance)();
// Nova's CSystemLink: whether LiNK runs.
static const DWORD NovaLinkOn=0xC0;
// Nova registers callbacks of its own at xam (slot 2) at each title's load,
// LiNK on or off, and takes them back when the title ends (+0xD0 is 1 while
// they're registered). xam takes one set of callbacks at a time: with Nova's
// there, it answered 2735 (WSAEALREADY) to the game's (seen on both
// consoles). Its two callbacks, before its function for 109 (Nova 0.7b.2):
static const DWORD NovaRegistered=0xD0;
static const DWORD NovaFramesBefore=0x18A0,NovaOtherBefore=0x18B0;
static const DWORD NovaFramesCode[4]={0x2B030000,0x409A0008,0x4E800020,0x4800006C}; // cmplwi cr6,r3,0; bne +8; blr; b
static const DWORD NovaOtherCode[4]={0x2B030000,0x409A0008,0x4E800020,0x48000014};

// Where a bl at at goes, or 0.
static DWORD CallTarget(const DWORD* at) {
    DWORD word=*at;
    if((word&0xFC000003)!=0x48000001) return 0;
    DWORD offset=word&0x03FFFFFC;
    if(offset&0x02000000) offset|=0xFC000000;
    return DWORD(at)+offset;
}
// Nova's function at address: where it compares the slot, the call it makes
// for slot 1 first (Nova's instance), and its call to xam's own for other
// slots.
struct NovaFunction { const DWORD* compare; const DWORD* instance; const DWORD* xam; };
static bool IsNovaFunction(DWORD address,NovaFunction& function) {
    const DWORD* code=(const DWORD*)address;
    // xam's own code is at 0x81..., plugins like Nova at 0x91....
    if(address<0x90000000 || !MmIsAddressValid((void*)code) || !MmIsAddressValid((void*)(code+40)) || code[0]!=0x7D8802A6) return false; // mflr r12
    for(int i=1;i<14;++i) {
        if(code[i]!=SlotOneCompare) continue;
        if((code[i+1]&0xFFFF8003)!=0x409A0000) return false; // bne cr6, forward
        const DWORD* other=code+i+1+((code[i+1]&0xFFFC)>>2);
        if(other>code+32 || !CallTarget(code+i+2)) return false;
        function.compare=code+i; function.instance=code+i+2; function.xam=NULL;
        for(const DWORD* call=other;call<other+6;++call) if(CallTarget(call)) { function.xam=call; break; }
        return function.xam!=NULL;
    }
    return false;
}
// The entry for ordinal in a module's export table, as Nova finds xam's: the
// security info's export table (+0x160), whose entries are addresses less
// the image base (its high half at +0x20); NULL if there is none.
static DWORD* ExportEntry(HANDLE module,DWORD ordinal,DWORD& base) {
    const BYTE* entry=(const BYTE*)module;
    if(!entry || !MmIsAddressValid((void*)(entry+0x58))) return NULL;
    const BYTE* header=*(const BYTE* const*)(entry+0x58);
    if(!header || !MmIsAddressValid((void*)(header+0x10))) return NULL;
    const BYTE* security=*(const BYTE* const*)(header+0x10);
    if(!security || !MmIsAddressValid((void*)(security+0x160))) return NULL;
    DWORD* table=*(DWORD* const*)(security+0x160);
    if(!table || !MmIsAddressValid(table) || !MmIsAddressValid(table+10)) return NULL;
    DWORD count=table[9],first=table[10];
    if(ordinal<first || ordinal-first>=count || !MmIsAddressValid(table+11+(ordinal-first))) return NULL;
    base=table[8]<<16;
    return table+11+(ordinal-first);
}

// The kinds of frames, for the log: source MAC, type, and for IPv4 the
// addresses, protocol and ports.
struct FrameKind { BYTE source[6],broadcast,protocol; WORD type,fromPort,toPort; DWORD from,to,count; };
static const int MaxKinds=16;
struct FrameKinds { FrameKind kinds[MaxKinds]; volatile LONG count,lock; volatile DWORD left; };
static void NoteKind(FrameKinds& table,const BYTE* frame,DWORD length) {
    if(!frame || length<14 || InterlockedCompareExchange(&table.lock,1,0)) return;
    FrameKind kind; memset(&kind,0,sizeof(kind));
    memcpy(kind.source,frame+6,6);
    kind.broadcast=frame[0]==0xFF ? 1 : (frame[0]&1) ? 2 : 0;
    kind.type=WORD(frame[12]<<8|frame[13]);
    if(kind.type==0x0800 && length>=34) {
        kind.protocol=frame[23];
        kind.from=DWORD(frame[26])<<24|DWORD(frame[27])<<16|DWORD(frame[28])<<8|frame[29];
        kind.to=DWORD(frame[30])<<24|DWORD(frame[31])<<16|DWORD(frame[32])<<8|frame[33];
        size_t header=size_t(frame[14]&15)*4;
        if((kind.protocol==6 || kind.protocol==17) && header>=20 && 14+header+4<=length) {
            kind.fromPort=WORD(frame[14+header]<<8|frame[15+header]);
            kind.toPort=WORD(frame[16+header]<<8|frame[17+header]);
        }
    }
    LONG count=table.count,i=0;
    for(;i<count;++i) {
        const FrameKind& k=table.kinds[i];
        if(!memcmp(k.source,kind.source,6) && k.broadcast==kind.broadcast && k.type==kind.type && k.protocol==kind.protocol
           && k.from==kind.from && k.to==kind.to && k.fromPort==kind.fromPort && k.toPort==kind.toPort) break;
    }
    if(i<count) ++table.kinds[i].count;
    else if(count<MaxKinds) { kind.count=1; table.kinds[count]=kind; table.count=count+1; }
    else ++table.left;
    InterlockedExchange(&table.lock,0);
}
static size_t PutIp(char* out,size_t at,size_t capacity,DWORD ip,DWORD port) {
    for(int i=0;i<4;++i) { if(i) at=Put(out,at,capacity,"."); at=PutNumber(out,at,capacity,(ip>>(24-8*i))&255,10,1); }
    at=Put(out,at,capacity,":");
    return PutNumber(out,at,capacity,port,10,1);
}
// Says which kinds of frames came, and starts over. Without the CRT's
// formatting, so the watcher can too (see SwapNote).
static void NoteKinds(FrameKinds& table,const char* what) {
    FrameKind kinds[MaxKinds];
    while(InterlockedCompareExchange(&table.lock,1,0)) Sleep(1);
    LONG count=table.count<MaxKinds ? table.count : MaxKinds;
    DWORD left=table.left;
    memcpy(kinds,table.kinds,sizeof(FrameKind)*count);
    table.count=0; table.left=0;
    InterlockedExchange(&table.lock,0);
    for(LONG i=0;i<count;++i) {
        const FrameKind& k=kinds[i];
        char text[160];
        size_t at=Put(text,0,sizeof(text),"from ");
        for(int b=0;b<6;++b) { if(b) at=Put(text,at,sizeof(text),"-"); at=PutNumber(text,at,sizeof(text),k.source[b],16,2); }
        at=Put(text,at,sizeof(text),k.broadcast==1 ? " to all" : k.broadcast==2 ? " to a group" : "");
        at=Put(text,at,sizeof(text),", type ");
        at=PutNumber(text,at,sizeof(text),k.type,16,4);
        if(k.type==0x0800) {
            at=Put(text,at,sizeof(text),", ");
            at=PutIp(text,at,sizeof(text),k.from,k.fromPort);
            at=Put(text,at,sizeof(text)," to ");
            at=PutIp(text,at,sizeof(text),k.to,k.toPort);
            at=Put(text,at,sizeof(text),", protocol ");
            at=PutNumber(text,at,sizeof(text),k.protocol,10,1);
        }
        SwapNote("System Link:   %s: %u frames %s.",what,k.count,text);
    }
    if(left) SwapNote("System Link:   %s: %u frames of other kinds.",what,left);
}

static BYTE* volatile LinkNova=NULL;
static NovaInstance LinkInstance=NULL;          // Nova's function that gives its instance
static SetCallbacks NovaSet=NULL,RealSet=NULL; // Nova's function for 109; xam's own, through Nova's import
static bool LinkToNova=false;                   // xbox_link=nova (or off) in NetDisc360.ini
static char LinkSetting[96]="";
static HANDLE LinkXam=NULL;
static DWORD* LinkEntry=NULL;                   // xam's export table entry for 109
static DWORD LinkBase=0;
static volatile bool LinkInstalled=false,LinkTried=false,LinkActive=false,LinkRegistered=false;
static volatile DWORD LinkSets=0;
static volatile LONG LinkXamResult=-1,LinkXamRetry=-1;
static int LinkFirstMode=0;                     // xbox_link_first: 0 filter, 1 raw (the game's own), 2 none
static volatile bool LinkDetail=false;          // xbox_link_log=1: the kinds of frames, the first ones, and notes every 5 s
static void* LinkNovaFrames=NULL;               // Nova's own callbacks, to give back
static void* LinkNovaOther=NULL;
static volatile bool LinkMovedNova=false;
static volatile LONG LinkNovaOff=-1,LinkNovaBack=-1; // what xam said to taking Nova's off and giving them back
static DWORD LinkNotedAt=0,LinkNotedSeen=0,LinkRegisteredAt=0; // the watcher's last progress note; when xam took the game's
static int LinkNotes=0;
// An IPv4 frame from or to 0.0.0.1, as original Xbox consoles send System
// Link. The frame may come with its Ethernet header or start at the IPv4
// header, so both are looked at.
static bool XboxIp(const BYTE* ip,DWORD length) {
    return length>=20 && (ip[0]>>4)==4 && ((!ip[12] && !ip[13] && !ip[14] && ip[15]==1) || (!ip[16] && !ip[17] && !ip[18] && ip[19]==1));
}
static bool XboxFrame(const BYTE* frame,DWORD length) {
    return (length>=34 && frame[12]==8 && !frame[13] && XboxIp(frame+14,length-14)) || XboxIp(frame,length);
}

// The first few frames each way, the first 64 bytes of each in hex, to see
// how xam hands them over; each said once.
static const int MaxDumps=4,DumpBytes=64;
struct FrameDumps { BYTE bytes[MaxDumps][DumpBytes]; DWORD lengths[MaxDumps]; volatile LONG count,noted; };
static void DumpFrame(FrameDumps& dumps,const BYTE* frame,DWORD length) {
    if(!frame || dumps.count>=MaxDumps) return;
    LONG at=InterlockedIncrement(&dumps.count)-1;
    if(at>=MaxDumps) return;
    dumps.lengths[at]=length;
    memcpy(dumps.bytes[at],frame,length<DWORD(DumpBytes) ? length : DWORD(DumpBytes));
}
static void NoteDumps(FrameDumps& dumps,const char* what) {
    LONG count=dumps.count<MaxDumps ? dumps.count : MaxDumps;
    for(LONG i=dumps.noted;i<count;++i) {
        char hex[DumpBytes*3+1]; size_t at=0; hex[0]=0;
        DWORD shown=dumps.lengths[i]<DWORD(DumpBytes) ? dumps.lengths[i] : DWORD(DumpBytes);
        for(DWORD b=0;b<shown;++b) { at=PutNumber(hex,at,sizeof(hex),dumps.bytes[i][b],16,2); at=Put(hex,at,sizeof(hex)," "); }
        SwapNote("System Link:   %s frame %u, %u bytes: %s",what,DWORD(i+1),dumps.lengths[i],hex);
    }
    if(count>dumps.noted) dumps.noted=count;
}
// Each of the game's two callbacks while xam has ours in front of them, and
// what came through: [0] xam's first, [1] its second.
struct LinkWay {
    TitleFrames volatile game;
    volatile LONG other;                        // what xam is told for the frames left to the console (xbox_link_other)
    volatile DWORD seen,unreadable,xbox,taken,left;
    volatile LONG odd;
    FrameKinds kinds;
    FrameDumps first,link;                      // the first frames, and the first System Link ones
};
static LinkWay LinkWays[2];
static const char* const LinkWayNames[2]={"first callback","second callback"};
static void ResetWay(LinkWay& way) {
    way.game=NULL;
    way.seen=way.unreadable=way.xbox=way.taken=way.left=0; way.odd=0;
    while(InterlockedCompareExchange(&way.kinds.lock,1,0)) Sleep(1);
    way.kinds.count=0; way.kinds.left=0;
    InterlockedExchange(&way.kinds.lock,0);
    way.first.count=way.first.noted=0; way.link.count=way.link.noted=0;
}
static void NoteWay(int w) {
    const LinkWay& way=LinkWays[w];
    SwapNote("System Link: %s: %u frames (%u unreadable), %u of them System Link, which the game got (it said 1 to %u, 0 to %u, last other %X); xam was told %u for the rest.",
             LinkWayNames[w],way.seen,way.unreadable,way.xbox,way.taken,way.left,DWORD(way.odd),DWORD(way.other));
}
// What xam calls with each frame, in front of one of the game's callbacks:
// hands the game the System Link ones and says what it did with them; every
// other frame is left to the console (0), for the disc stream.
static LONG LinkFrame(LinkWay& way,void* context,BYTE* frame,DWORD length,DWORD r6,DWORD r7,DWORD r8,DWORD r9,DWORD r10) {
    TitleFrames game=way.game;
    if(!game) return way.other;
    ++way.seen;
    if(!frame || length<14 || length>0x4000 || !MmIsAddressValid(frame) || !MmIsAddressValid(frame+length-1)) { ++way.unreadable; return way.other; }
    if(LinkDetail) { NoteKind(way.kinds,frame,length); DumpFrame(way.first,frame,length); }
    if(!LinkActive || !XboxFrame(frame,length)) return way.other;
    ++way.xbox;
    if(LinkDetail) DumpFrame(way.link,frame,length);
    LONG result=game(context,frame,length,r6,r7,r8,r9,r10);
    if(result==1) ++way.taken;
    else if(!result) ++way.left;
    else way.odd=result;
    return result;
}
static LONG LinkFirst(void* context,BYTE* frame,DWORD length,DWORD r6,DWORD r7,DWORD r8,DWORD r9,DWORD r10) {
    return LinkFrame(LinkWays[0],context,frame,length,r6,r7,r8,r9,r10);
}
static LONG LinkSecond(void* context,BYTE* frame,DWORD length,DWORD r6,DWORD r7,DWORD r8,DWORD r9,DWORD r10) {
    return LinkFrame(LinkWays[1],context,frame,length,r6,r7,r8,r9,r10);
}
// xam's export 109 once installed: for the game while it runs, xam gets its
// callbacks with LinkFirst and LinkSecond in front, on the game's thread (without
// callbacks it takes them back); everything else goes to Nova's, as before.
// Takes Nova's own callbacks off xam, to make room for the game's; true if
// it did.
static bool MoveNova() {
    BYTE* nova=LinkNova;
    if(LinkMovedNova || !nova || *(DWORD*)(nova+NovaRegistered)!=1) return false;
    LinkNovaOff=RealSet(2,NULL,NULL,NULL,0);
    LinkMovedNova=true;
    return true;
}
// Gives Nova its callbacks back at xam, as Nova registers them, unless it
// has already let go of them itself (its title ended).
static void GiveNovaBack() {
    if(!LinkMovedNova) return;
    LinkMovedNova=false;
    BYTE* nova=LinkNova;
    if(!nova || *(DWORD*)(nova+NovaRegistered)!=1) { LinkNovaBack=-2; return; }
    if(!LinkNovaFrames || !LinkNovaOther) { LinkNovaBack=-3; return; } // Nova registers them again at the next title's load
    LinkNovaBack=RealSet(2,LinkNovaFrames,LinkNovaOther,nova,0);
}
static LONG LinkSetCallbacks(DWORD slot,void* sent,void* received,void* context,DWORD more) {
    BYTE* nova=LinkNova;
    if(slot!=1 || !LinkActive || (nova && *(DWORD*)(nova+NovaLinkOn))) return NovaSet(slot,sent,received,context,more);
    ++LinkSets;
    if(!sent && !received) {
        if(LinkRegistered) { RealSet(1,NULL,NULL,NULL,0); LinkRegistered=false; }
        LinkWays[0].game=LinkWays[1].game=NULL;
        GiveNovaBack();
        return NovaSet(slot,sent,received,context,more);
    }
    // Both go through ours (xbox_link_first=raw gives xam the game's first
    // as it is, none leaves it out).
    LinkWays[0].game=(TitleFrames)sent; LinkWays[1].game=(TitleFrames)received;
    void* first=!sent || LinkFirstMode==2 ? NULL : LinkFirstMode==1 ? sent : (void*)LinkFirst;
    void* second=received ? (void*)LinkSecond : NULL;
    LinkRegisteredAt=GetTickCount(); LinkNotes=0;
    LONG xam=RealSet(1,first,second,context,more),retry=xam;
    if(retry && MoveNova()) retry=RealSet(1,first,second,context,more); // Nova's were in the way
    if(retry) { // taken: once more after taking it back
        RealSet(1,NULL,NULL,NULL,0);
        retry=RealSet(1,first,second,context,more);
    }
    LinkXamResult=xam; LinkXamRetry=retry;
    LinkRegistered=!retry;
    SwapNote("System Link: xam said %X (in the end %X) to the game's callbacks as slot 1 (first %X %s, second %X %s); Nova's own were %s (%X).",
             DWORD(xam),DWORD(retry),DWORD(sent),first==(void*)LinkFirst ? "behind ours" : first ? "as it is" : "left out",
             DWORD(received),second ? "behind ours" : "none",LinkMovedNova ? "taken off" : "left",DWORD(LinkNovaOff));
    if(LinkRegistered) return 0;
    LinkWays[0].game=LinkWays[1].game=NULL;
    GiveNovaBack();
    return NovaSet(slot,sent,received,context,more);
}
// On any launch: takes the game's callbacks back from xam (on the title's
// thread, as they were given: xam mustn't keep calling into a game that's
// gone) and says what came in.
static void StopLink() {
    if(!LinkActive) return;
    if(LinkRegistered) { RealSet(1,NULL,NULL,NULL,0); LinkRegistered=false; }
    GiveNovaBack();
    LinkActive=false; LinkWays[0].game=LinkWays[1].game=NULL;
    SwapNote("System Link: the game set its callbacks %u times; xam said %X (in the end %X) to them as slot 1.",LinkSets,DWORD(LinkXamResult),DWORD(LinkXamRetry));
    if(DWORD(LinkNovaOff)!=0xFFFFFFFF)
        SwapNote("System Link: Nova's own callbacks were taken off xam (it said %X) and given back (%X; FFFFFFFE: Nova had let go of them, FFFFFFFD: not found).",
                 DWORD(LinkNovaOff),DWORD(LinkNovaBack));
    for(int w=0;w<2;++w) {
        NoteWay(w);
        NoteKinds(LinkWays[w].kinds,LinkWayNames[w]);
        NoteDumps(LinkWays[w].first,LinkWayNames[w]);
        NoteDumps(LinkWays[w].link,"System Link");
        ResetWay(LinkWays[w]);
    }
    LinkSets=0; LinkNotedSeen=0; LinkNotes=0;
    LinkXamResult=LinkXamRetry=-1;
    LinkNovaOff=LinkNovaBack=-1;
}
// Whether the four instructions at at are code's.
static bool SameCode(const DWORD* at,const DWORD* code) {
    if(!MmIsAddressValid((void*)at) || !MmIsAddressValid((void*)(at+3))) return false;
    for(int i=0;i<4;++i) if(at[i]!=code[i]) return false;
    return true;
}
// From the watcher, with xbox_link_log=1, while xam has the game's
// callbacks: the counts so far every 5 s (a console that freezes never gets
// to StopLink), for the first two minutes whether they change or not, so the
// last note says when it froze; the kinds of frames for the first 30 s, and
// the first frames once.
static void NoteLinkProgress() {
    if(!LinkDetail || !LinkActive || !LinkRegistered) return;
    DWORD now=GetTickCount(),seen=LinkWays[0].seen+LinkWays[1].seen;
    if(now-LinkNotedAt<5000 || (seen==LinkNotedSeen && now-LinkRegisteredAt>120000)) return;
    LinkNotedAt=now; LinkNotedSeen=seen; ++LinkNotes;
    SwapNote("System Link: %u s in:",(now-LinkRegisteredAt)/1000);
    for(int w=0;w<2;++w) {
        NoteWay(w);
        if(LinkNotes<=6) NoteKinds(LinkWays[w].kinds,LinkWayNames[w]);
        NoteDumps(LinkWays[w].first,LinkWayNames[w]);
        NoteDumps(LinkWays[w].link,"System Link");
    }
}
// When the plugin starts: whether System Link is left to Nova.
static void ReadLinkSetting() {
    char value[16];
    const char* from=TuningValue("xbox_link",value,sizeof(value));
    LinkToNova=from && (!_stricmp(value,"nova") || !_stricmp(value,"off"));
    if(LinkToNova) sprintf_s(LinkSetting,"xbox_link=%s in %s",value,from);
}
// From the watcher (a system thread; no CRT calls here, see SwapNote), until
// done once this boot: once Nova's function for 109 is in xam's export table,
// puts LinkSetCallbacks there in its place.
static void WatchLink() {
    if(LinkInstalled || LinkTried || LinkToNova) return;
    if(!LinkEntry) {
        HANDLE module=NULL;
        DWORD base=0;
        DWORD* entry=XexGetModuleHandle("xam.xex",&module)<0 ? NULL : ExportEntry(module,SetCallbacksOrdinal,base);
        if(!entry) { LinkTried=true; SwapNote("System Link: xam's export table isn't where Nova's is found; left to Nova."); return; }
        LinkXam=module; LinkBase=base; LinkEntry=entry;
    }
    DWORD at=LinkBase+*LinkEntry;
    if(at<0x90000000) return; // xam's own still: Nova isn't loaded yet
    if(at==DWORD(LinkSetCallbacks)) { LinkInstalled=true; return; }
    LinkTried=true;
    void* address=NULL;
    if(XexGetProcedureAddress(LinkXam,SetCallbacksOrdinal,&address)<0 || DWORD(address)!=at) {
        SwapNote("System Link: xam's export table reads %X where xam says %X; left to Nova.",at,DWORD(address));
        return;
    }
    NovaFunction set;
    if(!IsNovaFunction(at,set)) { SwapNote("System Link: xam's export 109 (%X) isn't Nova's function as known; left as it is.",at); return; }
    NovaInstance instance=(NovaInstance)CallTarget(set.instance);
    SetCallbacks real=(SetCallbacks)CallTarget(set.xam);
    if(!instance || !real) { SwapNote("System Link: Nova's function for 109 (%X) doesn't call what it should; left to Nova.",at); return; }
    LinkInstance=instance; NovaSet=(SetCallbacks)at; RealSet=real;
    const DWORD* novaFrames=(const DWORD*)(at-NovaFramesBefore);
    const DWORD* novaOther=(const DWORD*)(at-NovaOtherBefore);
    if(SameCode(novaFrames,NovaFramesCode) && SameCode(novaOther,NovaOtherCode)) {
        LinkNovaFrames=(void*)novaFrames; LinkNovaOther=(void*)novaOther;
    } else SwapNote("System Link: Nova's own callbacks aren't where Nova 0.7b.2 has them; while a game has System Link, Nova gets its back only at the next title.");
    __sync(); // all of that before anyone can call LinkSetCallbacks
    *LinkEntry=DWORD(LinkSetCallbacks)-LinkBase;
    FlushCode(LinkEntry,4);
    if(XexGetProcedureAddress(LinkXam,SetCallbacksOrdinal,&address)<0 || DWORD(address)!=DWORD(LinkSetCallbacks)) {
        SwapNote("System Link: xam's export 109 reads %X after the change, not NetDisc360's %X; left to Nova.",DWORD(address),DWORD(LinkSetCallbacks));
        return;
    }
    LinkInstalled=true;
    SwapNote("System Link: xam's export 109 goes through NetDisc360 now (Nova's is %X); original Xbox games get System Link frames from xam.",at);
}
// When the emulator starts: System Link for this game, unless LiNK is on.
// xbox_link_other=1 in NetDisc360.ini tells xam 1 instead of 0 for the
// frames left to the console.
static void StartLink() {
    StopLink();
    if(LinkToNova) { SwapNote("System Link: left to Nova (%s).",LinkSetting); return; }
    if(!LinkInstalled) {
        SwapNote(LinkTried ? "System Link: xam's export 109 doesn't go through NetDisc360 (see above); left to Nova."
                           : "System Link: Nova's function for 109 never showed up in xam's export table (is Nova loaded?); left as it is.");
        return;
    }
    BYTE* nova=LinkInstance();
    if(!nova || !MmIsAddressValid(nova+NovaLinkOn)) { SwapNote("System Link: no Nova instance; left to Nova."); return; }
    if(*(DWORD*)(nova+NovaLinkOn)) { SwapNote("System Link: LiNK is on, so it's left to Nova."); return; }
    LinkNova=nova;
    char value[16];
    for(int w=0;w<2;++w) ResetWay(LinkWays[w]);
    LinkWays[0].other=LinkWays[1].other=TuningValue("xbox_link_other",value,sizeof(value)) && !strcmp(value,"1") ? 1 : 0;
    if(TuningValue("xbox_link_first_other",value,sizeof(value))) LinkWays[0].other=!strcmp(value,"1") ? 1 : 0;
    LinkFirstMode=!TuningValue("xbox_link_first",value,sizeof(value)) ? 0 : !_stricmp(value,"raw") ? 1 : !_stricmp(value,"none") ? 2 : 0;
    LinkDetail=TuningValue("xbox_link_log",value,sizeof(value)) && !strcmp(value,"1");
    LinkRegistered=false;
    LinkActive=true;
    SwapNote("System Link: on for this game; it gets System Link frames, the console keeps the rest.");
}
// The emulator starting, for a disc or a copy on a drive.
static bool XefuStart(const char* path) {
    const char* name=path ? strrchr(path,'\\') : NULL;
    return name && !_strnicmp(name+1,"xefu",4) && _strnicmp(name+1,"xefutitle",9);
}
// Whether path from mountPath is the console starting the emulator for an
// original Xbox disc.
static bool EmulatorStart(const char* path,const char* mountPath) {
    return mountPath && !_stricmp(mountPath,DiscDevice) && XefuStart(path);
}

// xefu or config_loader_xefu, then letters, digits and _ (see server/xefu.h).
static bool XefuName(const char* name) {
    size_t start=!strncmp(name,"xefu",4) ? 4 : !strncmp(name,"config_loader_xefu",18) ? 18 : 0;
    if(!start || !strncmp(name,"xefutitle",9) || strlen(name)>start+24) return false;
    for(const char* c=name+start;*c;++c) if(!isalnum((unsigned char)*c) && *c!='_') return false;
    return true;
}

// ---- Tiles ----

// Whether xex (from mountPath, if given) is a NetISO tile: default.xex next to
// a netiso.ini with iso= and title_id=. Folder is then where to read them.
static bool IsTile(const char* xex,const char* mountPath,Settings& settings) {
    if(!xex) return false;
    // Every title Aurora starts comes through here. A tile's path is short
    // (Hdd1:\NetDisc360\Games\<folder>\default.xex); a longer one, with room left for
    // its device name and netiso.ini, is someone else's, and the _s calls
    // below would end Aurora over it.
    if(strlen(xex)+(mountPath ? strlen(mountPath)+1 : 0)>=MAX_PATH-64) return false;
    char path[MAX_PATH];
    if(mountPath && mountPath[0]) sprintf_s(path,"%s\\%s",mountPath,xex); else strcpy_s(path,xex);
    char* name=strrchr(path,'\\');
    if(!name || _stricmp(name+1,GameXex)) return false;
    *name=0;
    DevicePath(path,TileDevice,sizeof(TileDevice));
    // A device path is read through a link to its folder.
    if(path[0]=='\\') {
        if(LinkDrive(TileLink,path)<0) return false;
        strcpy_s(Folder,TileRoot);
    } else strcpy_s(Folder,path);
    char ini[MAX_PATH]; sprintf_s(ini,"%s\\%s",Folder,IniName);
    if(!ReadText(ini,Ini,sizeof(Ini)) || !ReadSettings(Ini,settings)) { UnlinkDrive(TileLink); return false; }
    OpenLog(Folder);
    Note("NetDisc360.xex %s%s%s",NETDISC_VERSION,NETDISC_COMMIT[0] ? " " : "",NETDISC_COMMIT);
    Note("Tile %s",path);
    Note("ISO %s, Title ID %08X, Media ID %08X",settings.iso,settings.titleId,settings.mediaId);
    Note("NetDisc360's disc drive: %s",disc::Note());
    if(disc::Active()) return true;
    Note("NetISO reads: %s.",ReadLimitNote);
    Note("NetISO's receive buffer: %s; set on %ld connection(s), refused on %ld.",ReceiveNote,ReceiveSets,ReceiveRefusals);
    // Tried again for every tile: DllMain's try fails when launch.ini loads
    // NetISO.xex after this plugin, and the tile's launcher needs it too.
    const char* unpatched=PatchUnload();
    if(unpatched) Note("Can't skip NetISO's unload call: %s.",unpatched);
    else Note("NetISO's unload call: skipped for mounts not asked from the Guide.");
    return true;
}

// The launches the plugin makes itself go straight to xam, also when one of
// xam's two calls goes on through the other. A launch that works doesn't
// return (the title ends), so this is the thread and the time, not a flag to
// clear: another thread, or the same one later, is a new launch. xam's call
// through the other hook comes within 30 ms (seen in the logs), so the time
// is short: the next Aurora's thread can have the same ID, and with a minute
// GTA V's tile, started 49 s after Halo Reach's, was passed on as "not a
// tile", got no disc swaps, and the console froze in Nova's swap.
static const DWORD SkipMs=5000;
static volatile DWORD SkipThread=0,SkipSince=0;
static void Skip(bool on) {
    SkipSince=GetTickCount();
    SkipThread=on ? GetCurrentThreadId() : 0;
}
static bool Skipping() {
    return SkipThread==GetCurrentThreadId() && GetTickCount()-SkipSince<SkipMs;
}
// One tile at a time.
static volatile LONG Busy=0;

// Mounts the tile's ISO and starts the disc. Returns only if it couldn't:
// Fallback when the tile's launcher should try, Cancelled when nothing should
// start.
static Outcome StartTile(const Settings& settings) {
    Outcome outcome=Mount(settings);
    if(outcome==Cancelled) {
        Note("Back to Aurora.");
        CloseLog();
        UnlinkDrive(TileLink);
        return Cancelled;
    }
    bool mounted=outcome==Started;
    LONG status=mounted ? LinkDrive(AuroraDiscLink,DiscDevice) : 0;
    if(status<0) Note("Can't link %s (status %08X).",AuroraDiscLink,status);
    if(mounted && status>=0) {
        Note("Starting %s, as Aurora's disc entry does",AuroraDiscXex);
        CloseLog();
        ArmSwap();
        Skip(true);
        DWORD result=((LaunchTitle)LaunchTitleHook.stub)(AuroraDiscXex,0);
        Skip(false);
        OpenLog(Folder);
        Note("XamLoaderLaunchTitle returned %08X.",result);
    }
    Note("Starting the tile's own launcher instead.");
    CloseLog();
    UnlinkDrive(TileLink);
    return Fallback;
}
// Tries a launch the plugin's way: NotTile when it isn't a tile (xam starts
// it as asked), Fallback when it's a tile the plugin couldn't start (xam
// starts the tile's launcher), Cancelled when nothing should start.
enum Handling { NotTile, TileFallback, TileCancelled };
static Handling Handled(const char* path,const char* mountPath) {
    if(Skipping() || InterlockedCompareExchange(&Busy,1,0)) return NotTile;
    Settings settings;
    Handling handling=NotTile;
    if(IsTile(path,mountPath,settings)) {
        strcpy_s(LastTile.folder,TileDevice); LastTile.titleId=settings.titleId; LastTile.at=GetTickCount();
        if(!IniValue(Ini,"xefu",LastTile.xefu,sizeof(LastTile.xefu)) || !XefuName(LastTile.xefu)) LastTile.xefu[0]=0;
        else Note("Original Xbox emulator: %s (from netiso.ini).",LastTile.xefu);
        SwapLogTo(LastTile.folder);
        PrepareDiscs(settings);
        // The tile's own launcher starts it (see the top of this file);
        // tiles=aurora in netiso.ini mounts from inside Aurora instead.
        char value[16];
        if(!IniValue(Ini,"tiles",value,sizeof(value)) || _stricmp(value,"aurora")) {
            Note("The tile's own launcher starts it (tiles=aurora would mount from Aurora).");
            CloseLog();
            UnlinkDrive(TileLink);
            handling=TileFallback;
        } else handling=StartTile(settings)==Cancelled ? TileCancelled : TileFallback;
    }
    InterlockedExchange(&Busy,0);
    if(handling==TileFallback) Skip(true);
    return handling;
}
// What xam's launch calls get back for a tile that was cancelled.
static const DWORD CancelledLaunch=ERROR_NOT_READY;
static const char* LaunchKind(Handling handling,bool disc) { return handling!=NotTile ? "a tile" : disc ? "the disc" : "not a tile"; }
// A disc change under a running game can end it the way opening the tray
// does: xam starts the dashboard, an empty path (flags 2000 on swap9, 0.1 s
// after the mount). Shortly after a swap of a tile's game, that start
// becomes the disc's, so the console boots the disc just put in instead of
// going back to Aurora.
static const DWORD SwapRestartMs=30000;
static bool SwapRestart(const char* path,DWORD flags) {
    if((path && path[0]) || !SwapStartedAt || GetTickCount()-SwapStartedAt>=SwapRestartMs || !TileFresh()) return false;
    SwapStartedAt=0;
    SwapNote("Launch %s (flags %X) during a disc swap: starting %s instead.",path ? "\"\"" : "(no path)",flags,AuroraDiscXex);
    return true;
}
static DWORD StartSwappedDisc() {
    Skip(true);
    DWORD result=((LaunchTitle)LaunchTitleHook.stub)(AuroraDiscXex,0);
    Skip(false);
    return result;
}
// Going home after a game from the drive's disc: see WatchEject. Not for
// the dashboard start a disc swap makes (SwapRestart takes it when it can):
// that disc is the one the game asked for.
static bool EndsWith(const char* text,const char* end) {
    size_t n=strlen(text),m=strlen(end);
    return n>=m && !_stricmp(text+n-m,end);
}
static bool HomeLaunch(const char* path) {
    return !path || !path[0] || EndsWith(path,"\\dash.xex") || EndsWith(path,"\\aurora.xex");
}
static void EjectAfterGame(const char* path,DWORD flags) {
    if(!HomeLaunch(path) || !disc::Active() || !PlayedFromDisc) return;
    if(SwapStartedAt && GetTickCount()-SwapStartedAt<SwapRestartMs) return;
    if(!InterlockedExchange(&PlayedFromDisc,0)) return;
    netdisc::Status status;
    disc::GetStatus(status);
    if(status.state!=netdisc::StateMounted || !status.ticket) return;
    EjectAt=GetTickCount()+EjectDelayMs;
    InterlockedExchange(&EjectTicket,LONG(status.ticket));
    SwapNote("Launch %s (flags %X) after a game from the drive's disc: it's ejected in %u s.",path && path[0] ? path : "of the Xbox home",flags,EjectDelayMs/1000);
}
static DWORD LaunchTitleHooked(const char* path,DWORD flags) {
    if(SwapRestart(path,flags)) return StartSwappedDisc();
    Handling handling=Handled(path,NULL);
    if(handling==TileCancelled) return CancelledLaunch;
    bool disc=handling==NotTile && DiscStart(path,NULL);
    NoteLaunch(path,NULL,flags,LaunchKind(handling,disc));
    if(disc) { ArmSwap(); InterlockedExchange(&PlayedFromDisc,1); }
    else if(handling==NotTile) EjectAfterGame(path,flags);
    StopLink();
    DWORD result=((LaunchTitle)LaunchTitleHook.stub)(path,flags);
    if(handling==TileFallback) Skip(false);
    return result;
}
static DWORD LaunchTitleExHooked(const char* path,const char* mountPath,const char* commandLine,DWORD flags) {
    if(SwapRestart(path,flags)) return StartSwappedDisc();
    Handling handling=Handled(path,mountPath);
    if(handling==TileCancelled) return CancelledLaunch;
    bool disc=handling==NotTile && DiscStart(path,mountPath);
    NoteLaunch(path,mountPath,flags,LaunchKind(handling,disc));
    if(disc) { ArmSwap(); InterlockedExchange(&PlayedFromDisc,1); }
    static char emulator[MAX_PATH];
    if(handling==NotTile && !disc && EmulatorStart(path,mountPath)) {
        // An original Xbox game: the emulator plays the drive's disc.
        InterlockedExchange(&PlayedFromDisc,1);
        StartLink();
        path=Emulator(path,mountPath,emulator,sizeof(emulator));
    } else if(handling==NotTile && !disc && XefuStart(path)) StartLink();
    else {
        if(handling==NotTile && !disc) EjectAfterGame(path,flags);
        StopLink();
    }
    DWORD result=((LaunchTitleEx)LaunchTitleExHook.stub)(path,mountPath,commandLine,flags);
    if(handling==TileFallback) Skip(false);
    return result;
}

BOOL APIENTRY DllMain(HANDLE module,DWORD reason,LPVOID reserved) {
    UNREFERENCED_PARAMETER(reserved);
    if(reason==DLL_PROCESS_ATTACH) {
        HANDLE xam=NULL; void* address=NULL;
        if(XexGetModuleHandle("xam.xex",&xam)>=0 && XexGetProcedureAddress(xam,QueueNoticeOrdinal,&address)>=0) Notice=(QueueNotice)address;
        WriteSaveRegisters();
        // Both or neither: a launch must not go through one hook into the other half-done.
        if(HookStart(LaunchTitleHook,LaunchTitleOrdinal,LaunchTitleHooked,LaunchTitleStub)
           && !HookStart(LaunchTitleExHook,LaunchTitleExOrdinal,LaunchTitleExHooked,LaunchTitleExStub))
            Unhook(LaunchTitleHook);
        // With NetISO.xex loaded before this plugin in launch.ini, its unload
        // call, read size and receive buffer are patched (if it comes after,
        // the first tile patches its unload call). Without it, this plugin's
        // own drive starts and is the disc drive at once (as NetISO.xex did).
        FindOwnFolder(module);
        PatchUnload();
        PatchReadLimit();
        PatchReceiveBuffer();
        StartDrive();
        FindSwapExports();
        ReadLinkSetting();
        StartWatcher();
        // The LAN party's guest profiles, made here under Aurora (profiles_job.h).
        profilejob::Start(Note,Show);
    } else if(reason==DLL_PROCESS_DETACH) {
        profilejob::Stop();
        disc::Stop();
        StopWatcher();
        UnpatchReceiveBuffer();
        UnpatchUnload();
        Unhook(LaunchTitleExHook);
        Unhook(LaunchTitleHook);
    }
    return TRUE;
}
