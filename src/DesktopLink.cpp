#include "DesktopLink.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "LuaBinding.h"
#include "LuaManager.h"
#include "NetworkManager.h"
#include "PrefsManager.h"
#include "RageFileManager.h"
#include "RageLog.h"
#include "RageUtil.h"
#include "global.h"

#if defined(_WIN32)
#include <windows.h>
//
#include <shellapi.h>
#include <shlobj.h>
#elif defined(UNIX)
#include <spawn.h>
#include <sys/wait.h>

#include <thread>
extern char** environ;
#endif

namespace fs = std::filesystem;

const char* const DesktopLink::DOWNLOADS_MOUNT = "/@BrowserDownloads";

namespace {
fs::path FindDownloadsDir() {
#if defined(_WIN32)
  PWSTR szPath = nullptr;
  fs::path ret;
  if (SUCCEEDED(SHGetKnownFolderPath(
          FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &szPath))) {
    ret = szPath;
  }
  CoTaskMemFree(szPath);
  return ret;
#else
  const char* szHome = std::getenv("HOME");
  if (szHome == nullptr || *szHome == '\0') {
    return fs::path();
  }
  const fs::path home(szHome);
  // The desktop can put this folder somewhere else, or translate its name.
  const char* szConfig = std::getenv("XDG_CONFIG_HOME");
  std::ifstream f(
      (szConfig != nullptr && *szConfig != '\0' ? fs::path(szConfig)
                                                : home / ".config") /
      "user-dirs.dirs");
  const std::string sKey = "XDG_DOWNLOAD_DIR=\"";
  for (std::string sLine; std::getline(f, sLine);) {
    if (sLine.compare(0, sKey.size(), sKey) != 0) {
      continue;
    }
    std::string sDir = sLine.substr(sKey.size());
    sDir = sDir.substr(0, sDir.find('"'));
    if (sDir.compare(0, 6, "$HOME/") == 0) {
      return home / sDir.substr(6);
    }
    if (!sDir.empty() && sDir.front() == '/') {
      return fs::path(sDir);
    }
  }
  return home / "Downloads";
#endif
}

/* The folder can be on a drive that comes and goes, so it's looked up again
 * until it exists. */
const fs::path& GetDownloadsDir() {
  static fs::path dir;
  if (dir.empty()) {
    const fs::path found = FindDownloadsDir();
    std::error_code ec;
    if (!found.empty() && fs::is_directory(found, ec)) {
      try {
        if (FILEMAN->Mount(
                "dirro", found.generic_string(),
                DesktopLink::DOWNLOADS_MOUNT)) {
          dir = found;
        }
      } catch (const std::exception&) {
        LOG->Warn("The path of the downloads folder can't be used.");
      }
    }
  }
  return dir;
}

bool IsZip(const fs::path& path) {
  std::string sExt = path.extension().string();
  std::transform(sExt.begin(), sExt.end(), sExt.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return sExt == ".zip" || sExt == ".smzip";
}

/* Hands an address to the desktop. The caller has checked it. */
bool OpenAddress(const std::string& sAddress) {
#if defined(_WIN32)
  const std::wstring sWide(sAddress.begin(), sAddress.end());
  const auto iResult = reinterpret_cast<INT_PTR>(ShellExecuteW(
      nullptr, L"open", sWide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  if (iResult <= 32) {
    LOG->Warn(
        "Couldn't open %s (error %i)", sAddress.c_str(),
        static_cast<int>(iResult));
    return false;
  }
  return true;
#elif defined(UNIX)
  std::string sProgram = "xdg-open", sArg = sAddress;
  char* argv[] = {sProgram.data(), sArg.data(), nullptr};
  pid_t pid;
  if (posix_spawnp(&pid, argv[0], nullptr, nullptr, argv, environ) != 0) {
    LOG->Warn("Couldn't open %s", sAddress.c_str());
    return false;
  }
  // Collect it when it ends, or it would stay around as a zombie.
  std::thread([pid]() { waitpid(pid, nullptr, 0); }).detach();
  return true;
#else
  LOG->Warn("Couldn't open %s: not supported here", sAddress.c_str());
  return false;
#endif
}

bool IsPlainAddress(const std::string& s) {
  return !s.empty() && s.size() < 2000 &&
         std::all_of(s.begin(), s.end(), [](unsigned char c) {
           return c > ' ' && c < 0x7F && c != '"' && c != '\'' && c != '\\' &&
                  c != '<' && c != '>' && c != '`' && c != '|' && c != '^';
         });
}

/* The number that Steam knows this game by, or empty if Steam didn't start it.
 * Games from the store use their app ID. Shortcuts to other games have a 64-bit
 * ID instead, with the number of the shortcut in the upper half. */
std::string GetSteamId() {
  for (const char* szName : {"SteamGameId", "SteamOverlayGameId"}) {
    const char* szValue = std::getenv(szName);
    if (szValue == nullptr || *szValue == '\0') {
      continue;
    }
    char* szEnd = nullptr;
    const unsigned long long iId = std::strtoull(szValue, &szEnd, 10);
    if (*szEnd != '\0' || iId == 0) {
      continue;
    }
    const unsigned long long iUpper = iId >> 32;
    return std::to_string(iUpper != 0 ? iUpper : (iId & 0xFFFFFF));
  }
  return std::string();
}

bool g_bLayoutHeld = false;
}  // namespace

std::int64_t DesktopLink::Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             fs::file_time_type::clock::now().time_since_epoch())
      .count();
}

void DesktopLink::ListArchives(std::vector<Archive>& vOut) {
  const fs::path& dir = GetDownloadsDir();
  if (dir.empty()) {
    return;
  }
  std::error_code ec;
  fs::directory_iterator it(
      dir, fs::directory_options::skip_permission_denied, ec);
  for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
    std::error_code ecFile;
    Archive a;
    try {
      if (!IsZip(it->path()) || !it->is_regular_file(ecFile)) {
        continue;
      }
      a.sName = it->path().filename().string();
    } catch (const std::exception&) {
      // A name that can't be written in the system's character set.
      continue;
    }
    a.iSize = it->file_size(ecFile);
    // Firefox reserves the name with an empty file and writes to a .part file.
    if (ecFile || a.iSize == 0) {
      continue;
    }
    std::error_code ecPart;
    fs::path part = it->path();
    part += ".part";
    if (fs::exists(part, ecPart)) {
      continue;
    }
    a.iTime = std::chrono::duration_cast<std::chrono::seconds>(
                  it->last_write_time(ecFile).time_since_epoch())
                  .count();
    vOut.push_back(a);
  }

  /* Files are opened through a listing that the game remembers. Forget it when
   * something changed, or new files would not be found. */
  static std::string sLast;
  std::string sNow;
  for (const Archive& a : vOut) {
    sNow += a.sName + "/" + std::to_string(a.iSize) + "/" +
            std::to_string(a.iTime) + "\n";
  }
  if (sNow != sLast) {
    sLast = sNow;
    FILEMAN->FlushDirCache(DOWNLOADS_MOUNT);
  }
}

std::string DesktopLink::GetArchiveSite(const std::string& sName) {
#if defined(_WIN32)
  if (sName.find_first_of("/\\:") != std::string::npos ||
      GetDownloadsDir().empty()) {
    return std::string();
  }
  // Windows browsers note where a file came from beside the file itself.
  std::string sReferrer, sHost;
  try {
    fs::path path = GetDownloadsDir() / sName;
    path += L":Zone.Identifier";
    std::ifstream f(path);
    for (std::string sLine; std::getline(f, sLine);) {
      const size_t iEquals = sLine.find('=');
      const size_t iStart = sLine.find("://");
      if (iEquals == std::string::npos || iStart == std::string::npos) {
        continue;
      }
      std::string sSite = sLine.substr(iStart + 3);
      sSite = sSite.substr(0, sSite.find_first_of("/:?#\r"));
      if (sLine.compare(0, iEquals, "ReferrerUrl") == 0) {
        sReferrer = sSite;
      } else if (sLine.compare(0, iEquals, "HostUrl") == 0) {
        sHost = sSite;
      }
    }
  } catch (const std::exception&) {
    return std::string();
  }
  return sReferrer.empty() ? sHost : sReferrer;
#else
  return std::string();
#endif
}

bool DesktopLink::OpenWebPage(const std::string& sUrl) {
  if (sUrl.compare(0, 8, "https://") != 0 || !IsPlainAddress(sUrl) ||
      NETWORK == nullptr || !NETWORK->IsUrlAllowed(sUrl)) {
    LOG->Warn("Not allowed to open %s", sUrl.c_str());
    return false;
  }
  return OpenAddress(sUrl);
}

void DesktopLink::UpdateSteamLayout() {
  static const std::string sId = GetSteamId();
  static bool bFailed = false;
  if (sId.empty() || bFailed) {
    return;
  }
  const bool bWanted = PREFSMAN->m_bBackgroundControllerInput;
  if (bWanted == g_bLayoutHeld) {
    return;
  }
  if (!bWanted) {
    ReleaseSteamLayout();
    return;
  }
  LOG->Info(
      "Steam started this game as %s: keeping its controller layout",
      sId.c_str());
  g_bLayoutHeld = OpenAddress("steam://forceinputappid/" + sId);
  bFailed = !g_bLayoutHeld;
}

void DesktopLink::ReleaseSteamLayout() {
  if (!g_bLayoutHeld) {
    return;
  }
  g_bLayoutHeld = false;
  OpenAddress("steam://forceinputappid/0");
}

// lua start
namespace {
int ListArchives(lua_State* L) {
  std::vector<DesktopLink::Archive> v;
  DesktopLink::ListArchives(v);
  lua_createtable(L, static_cast<int>(v.size()), 0);
  for (size_t i = 0; i < v.size(); ++i) {
    lua_createtable(L, 0, 3);
    lua_pushstring(L, v[i].sName.c_str());
    lua_setfield(L, -2, "name");
    lua_pushnumber(L, static_cast<lua_Number>(v[i].iSize));
    lua_setfield(L, -2, "size");
    lua_pushnumber(L, static_cast<lua_Number>(v[i].iTime));
    lua_setfield(L, -2, "time");
    lua_rawseti(L, -2, static_cast<int>(i) + 1);
  }
  return 1;
}
int Now(lua_State* L) {
  lua_pushnumber(L, static_cast<lua_Number>(DesktopLink::Now()));
  return 1;
}
int GetArchiveSite(lua_State* L) {
  lua_pushstring(L, DesktopLink::GetArchiveSite(SArg(1)).c_str());
  return 1;
}
int GetArchivePath(lua_State* L) {
  const std::string sPath =
      std::string(DesktopLink::DOWNLOADS_MOUNT) + "/" + SArg(1);
  lua_pushstring(L, sPath.c_str());
  return 1;
}
int OpenWebPage(lua_State* L) {
  lua_pushboolean(L, DesktopLink::OpenWebPage(SArg(1)));
  return 1;
}

const luaL_Reg DesktopLinkTable[] = {
    LIST_METHOD(ListArchives),   LIST_METHOD(Now),
    LIST_METHOD(GetArchiveSite), LIST_METHOD(GetArchivePath),
    LIST_METHOD(OpenWebPage),    {nullptr, nullptr}};
}  // namespace

LUA_REGISTER_NAMESPACE(DesktopLink)
