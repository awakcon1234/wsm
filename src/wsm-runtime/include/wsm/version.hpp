#pragma once
// WSM's own version. packaging\build-release.ps1 -Version and packaging\WSM-Setup.iss use the
// same number; the updater compares it with the newest GitHub release.
namespace wsm {
#ifdef WSM_VERSION_STRING
inline constexpr const char* kWsmVersion = WSM_VERSION_STRING;
#else
inline constexpr const char* kWsmVersion = "0.2.6";
#endif
}
