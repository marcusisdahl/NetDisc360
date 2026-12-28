// SPDX-License-Identifier: MIT
#pragma once
// Anonymous usage statistics. NetDisc360 keeps a few totals of its own
// (stats.ini next to the settings file): how much it has streamed to the
// consoles and how many games they started, since it was installed. These
// show on the dashboard's Statistics page whatever the user chose.
//
// Only when the user says yes (asked once, on the first start or after the
// update that brought this; Settings, Statistics changes it) it sends them,
// once a day, to NetDisc360's statistics Worker (stats/), with the number of
// games and consoles, its version and the kind of system: exactly what
// Report makes, which the dashboard shows as it is. Never game names,
// gamertags, console names, folders or addresses. The install id is random,
// made when the user says yes and dropped (and forgotten by the Worker)
// when they say no.
#include <string>
#include <vector>

namespace stats {

// The totals kept in file (made if need be).
void Open(const std::string& file);
void AddStreamed(unsigned long long bytes);
void AddStart();
unsigned long long Streamed();
double PeakRate();  // The most streamed to all consoles together in a second, in bytes.
long long Starts();
long long Since();  // When the totals began (Unix time).
// Writes the totals if they changed since the last write.
void Keep();

// The kind of system, as the Worker takes it: windows-11, windows-10,
// windows, docker, linux, macos or other.
std::string System(bool docker);
// A new random install id: 32 hex digits.
std::string NewInstall();

struct Facts {
    std::string install, version, system;
    long long games, consoles;
    // Games by kind: iso, extracted, god (Games on Demand), compressed, xbox1 (original Xbox).
    long long iso, extracted, god, compressed, xbox1;
    long long hoursPlayed;   // All play time on this computer, in whole hours.
    std::string tileMode;    // How new consoles get the games: folder, god or none.
    std::vector<std::string> features;  // Which of the Worker's known features are on.
    Facts() : games(0), consoles(0), iso(0), extracted(0), god(0), compressed(0), xbox1(0), hoursPlayed(0) {}
};
// The report as it is sent: JSON with only these fields.
std::string Report(const Facts& facts);

// The Worker's calls; false with why in error.
bool Send(const std::string& url, const std::string& report, std::string& error);
bool Forget(const std::string& url, const std::string& install, std::string& error);
// Everyone's totals (the Worker's /v1/summary) as JSON.
bool Everyone(const std::string& url, std::string& json, std::string& error);
}
