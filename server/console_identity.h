// SPDX-License-Identifier: MIT
#pragma once
#include "../shared/console_ping.h"
#include "titleupdates.h"
#include <cstdlib>
#include <map>
#include <set>
#include <string>

// LAN hints for statistics only. Network operations still address individual
// endpoints, even when two of them claim the same identity.
namespace consoleid {
inline bool Digest(const std::string& s,size_t length) {
    return s.size()==length && s.find_first_not_of("0123456789abcdef")==std::string::npos &&
           s!=std::string(length,'0') && s!=std::string(length,'f');
}

inline bool ValidUdn(const std::string& id) {
    if(id.size()!=36 || id[8]!='-' || id[13]!='-' || id[18]!='-' || id[23]!='-') return false;
    return Digest(id.substr(0,8)+id.substr(9,4)+id.substr(14,4)+id.substr(19,4)+id.substr(24),32);
}

// Also recognise Xbox media IDs saved before the plugin sent tokens. Only
// interpret the adapter suffix of the Xbox's serial-based UDN format.
inline std::string MediaAdapter(const std::string& id) {
    if(!ValidUdn(id) || id.compare(13,11,"-2000-0000-") ||
       (id.substr(0,8)+id.substr(9,4)).find_first_not_of("0123456789")!=std::string::npos) return "";
    if(id.substr(24)=="000000000000") return "";
    std::string input=consoleping::Domain;
    for(size_t i=24;i<36;i+=2) {
        int byte=int(std::strtol(id.substr(i,2).c_str(),NULL,16));
        if(i==24 && (byte&1)) return "";
        input+=char(byte);
    }
    return tu::Sha1Hex(input.data(),input.size()).substr(0,16);
}

struct Identity {
    std::string udn, serial, adapter;  // serial and adapter are digests.
    void Media(const std::string& id,const std::string& hash) {
        // Don't carry an old association over to the next Xbox at this IP.
        if((!hash.empty() && !serial.empty() && hash!=serial) ||
           (ValidUdn(id) && ValidUdn(udn) && id!=udn)) {
            serial.clear(); udn.clear(); adapter.clear();
        }
        if(ValidUdn(id)) udn=id;
        if(!hash.empty()) serial=hash;
        if(adapter.empty()) adapter=MediaAdapter(udn);
    }
    bool SetAdapter(const std::string& token) {
        bool changed=!adapter.empty() && adapter!=token;
        if(changed) { serial.clear(); udn.clear(); }
        adapter=token;
        return changed;
    }
    bool operator!=(const Identity& other) const {
        return udn!=other.udn || serial!=other.serial || adapter!=other.adapter;
    }
};

typedef std::map<std::string,Identity> Endpoints;
typedef std::map<std::string,std::string> Aliases;

// A weaker hint can join a partial record to a stronger one, but never
// collapse two different serials (or two different UDNs) on a conflict.
inline void Associate(Aliases& aliases,const std::string& hint,const std::string& key) {
    if(hint.empty() || key.empty()) return;
    auto result=aliases.emplace(hint,key);
    if(!result.second && result.first->second!=key) result.first->second.clear();
}
inline std::string Resolve(const Aliases& aliases,const std::string& hint) {
    auto found=aliases.find(hint);
    return found==aliases.end() ? hint : found->second;
}
inline long long Count(const Endpoints& endpoints) {
    Aliases serialByUdn, keyByAdapter;
    for(const auto& e:endpoints) Associate(serialByUdn,e.second.udn,e.second.serial);
    auto strongest=[&](const Identity& id) {
        return id.serial.empty() ? Resolve(serialByUdn,id.udn) : id.serial;
    };
    for(const auto& e:endpoints) {
        Associate(keyByAdapter,e.second.adapter,strongest(e.second));
    }
    std::set<std::string> unique;
    for(const auto& e:endpoints) {
        std::string key=strongest(e.second);
        if(key.empty()) key=Resolve(keyByAdapter,e.second.adapter);
        unique.insert(key.empty() ? "ip:"+e.first : key);
    }
    return (long long)unique.size();
}
}
