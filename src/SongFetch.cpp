#include "SongFetch.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "LuaBinding.h"
#include "LuaManager.h"
#include "NetworkManager.h"
#include "RageFileManager.h"
#include "RageLog.h"
#include "RageUtil.h"
#include "global.h"
#include "ixwebsocket/IXHttpClient.h"
#include "miniz.h"

using SongFetch::State;

namespace {
constexpr std::uint64_t kTailBytes = 128 * 1024;
constexpr std::uint64_t kSmallPiece = 64 * 1024;
constexpr std::uint64_t kLargestSong = 1024ull * 1024 * 1024;
// Every request is work for the site. When it takes more than this to find a
// song, the whole pack is the better way.
constexpr int kMostRequests = 90;
// Files this close to each other are fetched together.
constexpr std::uint64_t kSmallGap = 256 * 1024;

struct Job {
  std::string sUrl, sTitle, sArtist, sTarget;
};

std::thread g_Thread;
std::atomic<State> g_State{State::Idle};
std::atomic<bool> g_bCancel{false};
std::atomic<std::uint64_t> g_iGot{0}, g_iTotal{0};
std::mutex g_InfoMutex;
std::string g_sInfo;  // why it failed, or the folder of the song

void SetInfo(const std::string& s) {
  std::lock_guard<std::mutex> lock(g_InfoMutex);
  g_sInfo = s;
}

enum class Result { Ok, NoRanges, Error, Cancelled };

/* A file on a site, of which only some pieces are here. */
class RemoteFile {
 public:
  explicit RemoteFile(const std::string& sUrl) : m_sUrl(sUrl), m_Client(false) {
    NETWORK->SetUpClient(m_Client);
  }

  /* Get the last bytes, and find out how large the file is. */
  Result Open() {
    return Request("bytes=-" + std::to_string(kTailBytes), kTailBytes, false);
  }

  Result Fetch(std::uint64_t iFrom, std::uint64_t iBytes, bool bShowProgress) {
    iBytes = std::min(iBytes, m_iSize - iFrom);
    if (iBytes == 0) {
      return Result::Ok;
    }
    return Request(
        "bytes=" + std::to_string(iFrom) + "-" +
            std::to_string(iFrom + iBytes - 1),
        iBytes, bShowProgress);
  }

  std::uint64_t GetSize() const { return m_iSize; }
  Result GetLastResult() const { return m_LastResult; }
  const std::string& GetError() const { return m_sError; }
  int GetNumRequests() const { return m_iRequests; }
  /* From now on, everything has to be here already. */
  void SetOffline() { m_bOffline = true; }

  static size_t Read(void* pOpaque, mz_uint64 iOffset, void* pBuf, size_t n) {
    RemoteFile* pThis = static_cast<RemoteFile*>(pOpaque);
    char* p = static_cast<char*>(pBuf);
    size_t iDone = 0;
    while (iDone < n) {
      const std::uint64_t iAt = iOffset + iDone;
      if (iAt >= pThis->m_iSize) {
        break;
      }
      size_t iHere = pThis->Copy(iAt, p + iDone, n - iDone);
      if (iHere == 0) {
        if (pThis->m_bOffline || pThis->m_iRequests >= kMostRequests ||
            pThis->Fetch(
                iAt, std::max<std::uint64_t>(n - iDone, kSmallPiece), false) !=
                Result::Ok) {
          break;
        }
        iHere = pThis->Copy(iAt, p + iDone, n - iDone);
        if (iHere == 0) {
          break;
        }
      }
      iDone += iHere;
    }
    return iDone;
  }

 private:
  size_t Copy(std::uint64_t iAt, char* p, size_t n) const {
    // Pieces can overlap, so look through all that start before this.
    for (auto it = m_Pieces.upper_bound(iAt); it != m_Pieces.begin();) {
      --it;
      const std::uint64_t iInside = iAt - it->first;
      if (iInside < it->second.size()) {
        const size_t iCopy =
            std::min<std::uint64_t>(n, it->second.size() - iInside);
        std::memcpy(p, it->second.data() + iInside, iCopy);
        return iCopy;
      }
    }
    return 0;
  }

  Result Request(
      const std::string& sRange, std::uint64_t iExpected, bool bShowProgress) {
    for (int iTry = 0;; ++iTry) {
      m_LastResult = RequestOnce(sRange, iExpected, bShowProgress);
      if (m_LastResult != Result::Error || iTry == 2 || g_bCancel) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(700 * (iTry + 1)));
    }
    return g_bCancel ? (m_LastResult = Result::Cancelled) : m_LastResult;
  }

  Result RequestOnce(
      const std::string& sRange, std::uint64_t iExpected, bool bShowProgress) {
    ++m_iRequests;
    ix::HttpRequestArgsPtr args = m_Client.createRequest(m_sUrl, "GET");
    args->compress = false;
    args->connectTimeout = 20;
    args->transferTimeout = 3600;
    args->extraHeaders["User-Agent"] = NETWORK->GetUserAgent();
    args->extraHeaders["Range"] = sRange;

    std::string sBody;
    bool bTooMuch = false;
    const std::uint64_t iGotBefore = g_iGot;
    ix::HttpRequestArgs* pArgs = args.get();
    args->onChunkCallback = [&, pArgs](const std::string& sData) {
      sBody += sData;
      if (bShowProgress) {
        g_iGot = iGotBefore + sBody.size();
      }
      // A site that can't send parts begins to send everything.
      if (sBody.size() > iExpected) {
        bTooMuch = true;
        pArgs->cancel = true;
      }
    };
    size_t iLast = 0;
    auto lastData = std::chrono::steady_clock::now();
    args->onProgressCallback = [&, pArgs](int, int iTotal) {
      const auto now = std::chrono::steady_clock::now();
      if (sBody.size() != iLast) {
        iLast = sBody.size();
        lastData = now;
      } else {
        if (now - lastData > std::chrono::seconds(10)) {
          pArgs->cancel = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (iTotal > 0 && static_cast<std::uint64_t>(iTotal) > iExpected) {
        bTooMuch = true;
        pArgs->cancel = true;
      }
      if (g_bCancel) {
        pArgs->cancel = true;
      }
      return !g_bCancel && !bTooMuch;
    };

    const ix::HttpResponsePtr response =
        m_Client.request(m_sUrl, "GET", std::string(), args);
    const auto Fail = [&](const std::string& s) {
      m_sError = s;
      if (bShowProgress) {
        g_iGot = iGotBefore;
      }
      return Result::Error;
    };
    if (g_bCancel) {
      return Result::Cancelled;
    }
    if (bTooMuch || response->statusCode == 200 ||
        response->statusCode == 416) {
      return Result::NoRanges;
    }
    if (response->statusCode != 206) {
      return Fail(
          response->statusCode > 0
              ? "status " + std::to_string(response->statusCode)
              : "connection");
    }

    // "bytes 100-199/5000"
    unsigned long long iFrom = 0, iTo = 0, iSize = 0;
    const auto range = response->headers.find("Content-Range");
    if (range == response->headers.end() ||
        std::sscanf(
            range->second.c_str(), "bytes %llu-%llu/%llu", &iFrom, &iTo,
            &iSize) != 3 ||
        iTo < iFrom || iSize <= iTo) {
      return Result::NoRanges;
    }
    if (sBody.empty()) {
      sBody = response->body;
    }
    if (sBody.size() != iTo - iFrom + 1) {
      return Fail("incomplete");
    }
    if (m_iSize != 0 && m_iSize != iSize) {
      return Fail("the file changed");
    }
    m_iSize = iSize;
    m_Pieces[iFrom] = std::move(sBody);
    return Result::Ok;
  }

  std::string m_sUrl;
  ix::HttpClient m_Client;
  std::map<std::uint64_t, std::string> m_Pieces;
  std::uint64_t m_iSize = 0;
  int m_iRequests = 0;
  bool m_bOffline = false;
  Result m_LastResult = Result::Ok;
  std::string m_sError;
};

/* Only letters and numbers, so that punctuation doesn't matter. */
std::string Plain(const std::string& s) {
  std::string ret;
  for (const unsigned char c : s) {
    if (c >= 0x80 || std::isalnum(c)) {
      ret += static_cast<char>(c < 0x80 ? std::tolower(c) : c);
    }
  }
  return ret;
}

/* A tag near the start of a song file, such as #TITLE:x; */
std::string GetTag(const std::string& sText, const std::string& sTag) {
  const std::string sStart = "#" + sTag + ":";
  const auto it = std::search(
      sText.begin(), sText.end(), sStart.begin(), sStart.end(),
      [](unsigned char a, unsigned char b) {
        return std::toupper(a) == std::toupper(b);
      });
  if (it == sText.end()) {
    return std::string();
  }
  const size_t iFrom = (it - sText.begin()) + sStart.size();
  return sText.substr(iFrom, sText.find(';', iFrom) - iFrom);
}

struct Entry {
  mz_uint iIndex;
  std::string sName;
  std::uint64_t iOffset;
};

struct Candidate {
  std::string sDir, sFolder;
  mz_uint iSongFile;
  int iRank;
};

std::string Lower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

/* The folder of the song, with a slash at the end. Empty if it isn't found. */
std::string FindSong(
    mz_zip_archive& zip, const RemoteFile& file,
    const std::vector<Entry>& vEntries, const Job& job) {
  const std::string sTitle = Plain(job.sTitle), sArtist = Plain(job.sArtist);
  std::map<std::string, Candidate> byDir;
  for (const Entry& e : vEntries) {
    const size_t iDot = e.sName.rfind('.'), iSlash = e.sName.rfind('/');
    if (iDot == std::string::npos || iSlash == std::string::npos ||
        iSlash == 0 || e.sName.find("__MACOSX") != std::string::npos) {
      continue;
    }
    const std::string sExt = Lower(e.sName.substr(iDot));
    if (sExt != ".sm" && sExt != ".ssc") {
      continue;
    }
    const std::string sDir = e.sName.substr(0, iSlash + 1);
    if (byDir.count(sDir) != 0 && sExt == ".sm") {
      continue;
    }
    Candidate c;
    c.sDir = sDir;
    const size_t iParent = sDir.rfind('/', sDir.size() - 2);
    const size_t iStart = iParent == std::string::npos ? 0 : iParent + 1;
    c.sFolder = sDir.substr(iStart, sDir.size() - 1 - iStart);
    c.iSongFile = e.iIndex;
    const std::string sFolder = Plain(c.sFolder);
    if (sFolder == sTitle) {
      c.iRank = 0;
    } else if (!sTitle.empty() && sFolder.find(sTitle) != std::string::npos) {
      c.iRank = 1;
    } else if (
        sFolder.size() >= 4 && sTitle.find(sFolder) != std::string::npos) {
      c.iRank = 2;
    } else {
      c.iRank = 3;
    }
    byDir[sDir] = c;
  }

  std::vector<Candidate> v;
  for (const auto& it : byDir) {
    v.push_back(it.second);
  }
  std::stable_sort(
      v.begin(), v.end(),
      [](const Candidate& a, const Candidate& b) { return a.iRank < b.iRank; });

  std::string sSecond;
  for (const Candidate& c : v) {
    // Leave some requests for the song itself.
    if (g_bCancel || file.GetNumRequests() > kMostRequests - 8) {
      break;
    }
    // The title fits and only the artist is written differently: that's it,
    // unless a folder with a similar name says otherwise.
    if (!sSecond.empty() && c.iRank == 3) {
      break;
    }
    mz_zip_archive_file_stat info;
    if (!mz_zip_reader_file_stat(&zip, c.iSongFile, &info) ||
        info.m_uncomp_size > 32 * 1024 * 1024) {
      continue;
    }
    std::string sText(static_cast<size_t>(info.m_uncomp_size), '\0');
    if (!mz_zip_reader_extract_to_mem(
            &zip, c.iSongFile, sText.data(), sText.size(), 0)) {
      if (file.GetLastResult() != Result::Ok) {
        break;
      }
      continue;
    }
    sText.resize(std::min<size_t>(sText.size(), 20000));
    const std::string sHere = Plain(GetTag(sText, "TITLE"));
    if (sHere != sTitle && sHere + Plain(GetTag(sText, "SUBTITLE")) != sTitle) {
      continue;
    }
    if (sArtist.empty() || Plain(GetTag(sText, "ARTIST")) == sArtist) {
      return c.sDir;
    }
    if (sSecond.empty()) {
      sSecond = c.sDir;
    }
  }
  return sSecond;
}

State FromResult(const RemoteFile& file) {
  switch (file.GetLastResult()) {
    case Result::Cancelled:
      return State::Cancelled;
    case Result::Error:
      SetInfo(file.GetError());
      return State::Failed;
    default:
      return State::NeedsWholePack;
  }
}

State FetchWithZip(RemoteFile& file, mz_zip_archive& zip, const Job& job) {
  const mz_uint iCount = mz_zip_reader_get_num_files(&zip);
  std::vector<Entry> vEntries;
  std::vector<std::uint64_t> vStarts;
  for (mz_uint i = 0; i < iCount; ++i) {
    mz_zip_archive_file_stat info;
    if (!mz_zip_reader_file_stat(&zip, i, &info)) {
      return State::NeedsWholePack;
    }
    vStarts.push_back(info.m_local_header_ofs);
    if (info.m_is_directory) {
      continue;
    }
    std::string sName(info.m_filename);
    std::replace(sName.begin(), sName.end(), '\\', '/');
    vEntries.push_back({i, sName, info.m_local_header_ofs});
  }
  vStarts.push_back(zip.m_central_directory_file_ofs);
  std::sort(vStarts.begin(), vStarts.end());

  const std::string sDir = FindSong(zip, file, vEntries, job);
  if (g_bCancel) {
    return State::Cancelled;
  }
  if (sDir.empty()) {
    return FromResult(file);
  }

  // Which parts of the file are that? Each file reaches until the next one.
  std::vector<std::pair<std::uint64_t, std::uint64_t>> vParts;
  for (const Entry& e : vEntries) {
    if (e.sName.compare(0, sDir.size(), sDir) == 0) {
      const auto next =
          std::upper_bound(vStarts.begin(), vStarts.end(), e.iOffset);
      if (next == vStarts.end()) {
        return State::NeedsWholePack;
      }
      vParts.emplace_back(e.iOffset, *next);
    }
  }
  std::sort(vParts.begin(), vParts.end());
  std::vector<std::pair<std::uint64_t, std::uint64_t>> vJoined;
  std::uint64_t iTotal = 0;
  for (const auto& part : vParts) {
    if (!vJoined.empty() && part.first <= vJoined.back().second + kSmallGap) {
      vJoined.back().second = std::max(vJoined.back().second, part.second);
    } else {
      vJoined.push_back(part);
    }
  }
  for (const auto& part : vJoined) {
    iTotal += part.second - part.first;
  }
  if (iTotal > kLargestSong ||
      static_cast<int>(vJoined.size()) + file.GetNumRequests() >
          kMostRequests) {
    return State::NeedsWholePack;
  }
  g_iTotal = iTotal;
  LOG->Info(
      "Getting \"%s\" (%llu KB) out of a pack of %llu KB in %i parts",
      sDir.c_str(), static_cast<unsigned long long>(iTotal / 1024),
      static_cast<unsigned long long>(file.GetSize() / 1024),
      static_cast<int>(vJoined.size()));
  for (const auto& part : vJoined) {
    if (file.Fetch(part.first, part.second - part.first, true) != Result::Ok) {
      return FromResult(file);
    }
  }

  file.SetOffline();
  const int iStrip =
      static_cast<int>(std::count(sDir.begin(), sDir.end(), '/')) - 1;
  if (!FILEMAN->UnzipFrom(
          RemoteFile::Read, &file, file.GetSize(), job.sUrl, job.sTarget,
          iStrip, nullptr, sDir)) {
    SetInfo("disk");
    return State::Failed;
  }
  const size_t iParent = sDir.rfind('/', sDir.size() - 2);
  const size_t iStart = iParent == std::string::npos ? 0 : iParent + 1;
  SetInfo(sDir.substr(iStart, sDir.size() - 1 - iStart));
  return State::Done;
}

State Fetch(const Job& job) {
  RemoteFile file(job.sUrl);
  if (file.Open() != Result::Ok) {
    return FromResult(file);
  }
  mz_zip_archive zip = {};
  zip.m_pRead = RemoteFile::Read;
  zip.m_pIO_opaque = &file;
  if (!mz_zip_reader_init(&zip, file.GetSize(), 0)) {
    mz_zip_reader_end(&zip);
    return FromResult(file);
  }
  const State ret = FetchWithZip(file, zip, job);
  mz_zip_reader_end(&zip);
  return ret;
}
}  // namespace

bool SongFetch::Start(
    const std::string& sUrl, const std::string& sTitle,
    const std::string& sArtist, const std::string& sTarget) {
  if (g_State == State::Running || NETWORK == nullptr ||
      !NETWORK->IsUrlAllowed(sUrl)) {
    return false;
  }
  if (g_Thread.joinable()) {
    g_Thread.join();
  }
  g_bCancel = false;
  g_iGot = 0;
  g_iTotal = 0;
  SetInfo(std::string());
  g_State = State::Running;
  g_Thread = std::thread([job = Job{sUrl, sTitle, sArtist, sTarget}]() {
    const State result = Fetch(job);
    g_State = g_bCancel ? State::Cancelled : result;
  });
  return true;
}

void SongFetch::Cancel() { g_bCancel = true; }

void SongFetch::Shutdown() {
  Cancel();
  if (g_Thread.joinable()) {
    g_Thread.join();
  }
}

// lua start
namespace {
// Start(url, title, artist, "/Songs/Some pack") -> false if it can't
int Start(lua_State* L) {
  lua_pushboolean(L, SongFetch::Start(SArg(1), SArg(2), SArg(3), SArg(4)));
  return 1;
}
int Cancel(lua_State* /* L */) {
  SongFetch::Cancel();
  return 0;
}
// GetStatus() -> "running", bytes here, bytes in total, info
int GetStatus(lua_State* L) {
  static const char* const szNames[] = {"idle",  "running", "done",
                                        "whole", "failed",  "cancelled"};
  lua_pushstring(L, szNames[static_cast<int>(g_State.load())]);
  lua_pushnumber(L, static_cast<lua_Number>(g_iGot.load()));
  lua_pushnumber(L, static_cast<lua_Number>(g_iTotal.load()));
  std::lock_guard<std::mutex> lock(g_InfoMutex);
  lua_pushstring(L, g_sInfo.c_str());
  return 4;
}

const luaL_Reg SongFetchTable[] = {
    LIST_METHOD(Start),
    LIST_METHOD(Cancel),
    LIST_METHOD(GetStatus),
    {nullptr, nullptr}};
}  // namespace

LUA_REGISTER_NAMESPACE(SongFetch)
