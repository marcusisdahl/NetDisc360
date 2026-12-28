// SPDX-License-Identifier: MIT
// Anonymous usage statistics (see stats.h).
#include "stats.h"
#include "config.h"
#include "http.h"
#include "web.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/utsname.h>
#endif

namespace stats {
namespace {
std::mutex Lock;
std::string File_;
std::atomic<unsigned long long> StreamedBytes(0);
std::atomic<long long> GameStarts(0);
long long Began = 0;
unsigned long long KeptBytes = 0;
long long KeptStarts = -1;
const double Seconds = 20;

std::string Base(const std::string& url) {
    std::string base=url;
    while(!base.empty() && base[base.size()-1]=='/') base.erase(base.size()-1);
    return base;
}

// What went wrong with a call to the Worker, as the dashboard says it.
bool Answered(bool sent, int status, const std::string& body, const std::string& why, int want, std::string& error) {
    if(!sent) { error="NetDisc360's statistics couldn't be reached: "+why; return false; }
    if(status==want) return true;
    web::Value v;
    const web::Value* said=web::Parse(body,v) ? v.Get("error") : NULL;
    error="NetDisc360's statistics answered HTTP "+std::to_string(status)+(said && said->type==web::Value::String ? ": "+said->text : std::string("."));
    return false;
}
}  // namespace

void Open(const std::string& file) {
    std::lock_guard<std::mutex> hold(Lock);
    File_=file;
    config::File f;
    if(!file.empty() && f.Load(file)) {
        StreamedBytes=(unsigned long long)std::max(0LL,f.Number("streamed_bytes",0));
        GameStarts=std::max(0LL,f.Number("game_starts",0));
        Began=f.Number("since",0);
    }
    if(Began<=0) { Began=(long long)time(NULL); KeptStarts=-1; }
    else { KeptBytes=StreamedBytes; KeptStarts=GameStarts; }
}

void AddStreamed(unsigned long long bytes) { StreamedBytes+=bytes; }
void AddStart() { ++GameStarts; }
unsigned long long Streamed() { return StreamedBytes; }
long long Starts() { return GameStarts; }
long long Since() { std::lock_guard<std::mutex> hold(Lock); return Began; }

void Keep() {
    std::lock_guard<std::mutex> hold(Lock);
    const unsigned long long bytes=StreamedBytes;
    const long long starts=GameStarts;
    if(File_.empty() || (bytes==KeptBytes && starts==KeptStarts)) return;
    config::File f;
    f.Set("since",std::to_string(Began));
    f.Set("streamed_bytes",std::to_string(bytes));
    f.Set("game_starts",std::to_string(starts));
    if(f.Save(File_)) { KeptBytes=bytes; KeptStarts=starts; }
}

std::string System(bool docker) {
    if(docker) return "docker";
#ifdef _WIN32
    // GetVersionEx says 6.2 to programs without a manifest naming Windows
    // 10; ntdll's RtlGetVersion always tells the truth.
    typedef LONG (WINAPI *GetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW v; ZeroMemory(&v,sizeof(v)); v.dwOSVersionInfoSize=sizeof(v);
    HMODULE ntdll=GetModuleHandleW(L"ntdll.dll");
    GetVersionFn get=ntdll ? (GetVersionFn)(void*)GetProcAddress(ntdll,"RtlGetVersion") : NULL;
    if(!get || get(&v)!=0) return "windows";
    if(v.dwMajorVersion>=10) return v.dwBuildNumber>=22000 ? "windows-11" : "windows-10";
    return "windows";
#else
    struct utsname u;
    if(uname(&u)) return "other";
    std::string name=u.sysname;
    if(name=="Linux") return "linux";
    if(name=="Darwin") return "macos";
    return "other";
#endif
}

std::string NewInstall() { return web::NewSecret().substr(0,32); }

std::string Report(const Facts& facts) {
    web::Json j;
    j.Open('{').Set("v",1).Set("install",facts.install).Set("version",facts.version).Set("os",facts.system);
    j.Set("games",facts.games).Set("consoles",facts.consoles);
    j.Set("streamedGB",double((long long)(Streamed()/100000000ull))/10.0);  // In tenths of a GB, rounded down.
    j.Set("gameStarts",Starts()).Close('}');
    return j.Text();
}

bool Send(const std::string& url, const std::string& report, std::string& error) {
    http::Call call;
    call.method="POST"; call.url=Base(url)+"/v1/report"; call.type="application/json"; call.body=report; call.seconds=Seconds;
    if(!http::GoodUrl(call.url,"The statistics",error)) return false;
    int status=0; std::string body, why;
    bool sent=http::Send(call,status,body,why);
    return Answered(sent,status,body,why,204,error);
}

bool Forget(const std::string& url, const std::string& install, std::string& error) {
    http::Call call;
    call.method="DELETE"; call.url=Base(url)+"/v1/report/"+install; call.seconds=Seconds;
    if(!http::GoodUrl(call.url,"The statistics",error)) return false;
    int status=0; std::string body, why;
    bool sent=http::Send(call,status,body,why);
    return Answered(sent,status,body,why,204,error);
}

bool Everyone(const std::string& url, std::string& json, std::string& error) {
    http::Call call;
    call.method="GET"; call.url=Base(url)+"/v1/summary"; call.seconds=Seconds; call.most=256<<10;
    if(!http::GoodUrl(call.url,"The statistics",error)) return false;
    int status=0; std::string why;
    bool sent=http::Send(call,status,json,why);
    if(!Answered(sent,status,json,why,200,error)) return false;
    web::Value v;
    if(!web::Parse(json,v) || v.type!=web::Value::Object) { error="NetDisc360's statistics didn't answer as expected."; return false; }
    return true;
}
}
