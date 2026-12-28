// SPDX-License-Identifier: MIT
#pragma once

// Optional NetDisc360 extension to NetISO Ping. Both messages have zero
// length and an eight-byte reply. Older servers ignore index and offset,
// return ISVRokOK to the probe and never receive an adapter token.
namespace consoleping {
enum { Probe=0x4e44, Adapter=0x4e49, Version=1 };
static const char Accept[]="ISVRid01";
static const char Domain[]="NetDisc360/adapter/v1";
}
