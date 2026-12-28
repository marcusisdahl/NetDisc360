// SPDX-License-Identifier: MIT
#pragma once
#include "../shared/platform.h"
#include "../shared/console_ping.h"

extern "C" void __stdcall XeCryptSha(const BYTE*,DWORD,const BYTE*,DWORD,const BYTE*,DWORD,BYTE*,DWORD);

// A stable LAN hint for counting consoles, never a credential. Use the same
// first eight digest bytes as the server derives from an Xbox media UDN.
inline U64 AdapterToken(DWORD status,const XNADDR& address) {
    if(status==XNET_GET_XNADDR_PENDING || status==XNET_GET_XNADDR_NONE) return 0;
    const BYTE* mac=address.abEnet;
    if((mac[0]&1) || !(mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5])) return 0;
    BYTE digest[20];
    XeCryptSha((const BYTE*)consoleping::Domain,sizeof(consoleping::Domain)-1,mac,6,NULL,0,digest,sizeof(digest));
    U64 token=0;
    for(int i=0;i<8;++i) token=(token<<8)|digest[i];
    return token;
}
