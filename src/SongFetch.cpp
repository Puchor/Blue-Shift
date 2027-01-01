#include "SongFetch.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
// A song file that is read to show what is in it.
constexpr std::uint64_t kLargestText = 8 * 1024 * 1024;
// Every request is work for the site. When it takes more than this to find a
// song, the whole pack is the better way.
constexpr int kMostRequests = 90;
// Files this close to each other are fetched together.
constexpr std::uint64_t kSmallGap = 256 * 1024;

struct Job {
  std::string sUrl, sTitle, sArtist, sTarget, sFolder;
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

enum class Result {
  Ok,
  /** @brief The site only sends the whole file. */
  NoRanges,
  /** @brief A web page, and not a file. */
  Page,
  /** @brief It is somewhere else, see GetMovedTo. */
  Moved,
  Error,
  Cancelled,
};

std::string Lower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

/* Where "Location: sTo" on the page sFrom leads. */
std::string ResolveLocation(const std::string& sFrom, const std::string& sTo) {
  const std::string sStart = Lower(sTo.substr(0, 8));
  if (sStart == "https://" || sStart.compare(0, 7, "http://") == 0) {
    return sTo;
  }
  const size_t iHost = sFrom.find("://");
  if (sTo.empty() || iHost == std::string::npos) {
    return std::string();
  }
  if (sTo.compare(0, 2, "//") == 0) {
    return sFrom.substr(0, iHost + 1) + sTo;
  }
  // Another kind of address, such as "intent:".
  const size_t iColon = sTo.find(':');
  if (iColon != std::string::npos && iColon < sTo.find_first_of("/?#")) {
    return std::string();
  }
  const size_t iPath =
      std::min(sFrom.find_first_of("/?#", iHost + 3), sFrom.size());
  if (sTo[0] == '/') {
    return sFrom.substr(0, iPath) + sTo;
  }
  const size_t iEnd = std::min(sFrom.find_first_of("?#", iPath), sFrom.size());
  if (sTo[0] == '?') {
    return sFrom.substr(0, iEnd) + sTo;
  }
  const size_t iSlash = sFrom.rfind('/', iEnd == 0 ? 0 : iEnd - 1);
  if (iSlash == std::string::npos || iSlash < iPath) {
    return sFrom.substr(0, iPath) + "/" + sTo;
  }
  return sFrom.substr(0, iSlash + 1) + sTo;
}

/* A file on a site, of which only some pieces are here. */
class RemoteFile {
 public:
  /* pGot counts the bytes of a fetch that shows its progress. */
  RemoteFile(
      const std::string& sUrl, const std::atomic<bool>& bCancel,
      std::atomic<std::uint64_t>* pGot, bool bFollow)
      : m_sUrl(sUrl),
        m_Client(false),
        m_bCancel(bCancel),
        m_pGot(pGot),
        m_bFollow(bFollow) {
    NETWORK->SetUpClient(m_Client);
  }

  /* Get the last bytes, and find out how large the file is. */
  Result Open() {
    const Result result =
        Request("bytes=-" + std::to_string(kTailBytes), kTailBytes, false);
    if (result != Result::NoRanges) {
      return result;
    }
    // Some sites can't count from the end.
    if (Request("bytes=0-0", 1, false) != Result::Ok) {
      return m_LastResult == Result::Cancelled ? m_LastResult
                                               : (m_LastResult = result);
    }
    return Fetch(m_iSize - std::min(m_iSize, kTailBytes), kTailBytes, false);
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
  void ForgetNumRequests() { m_iRequests = 0; }
  const std::string& GetMovedTo() const { return m_sMovedTo; }
  /* What the site said about the whole file, when it can't send parts. */
  std::uint64_t GetWholeSize() const { return m_iWholeSize; }
  /* What was read can be fetched again. */
  void DropPieces() { m_Pieces.clear(); }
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
      if (m_LastResult != Result::Error || iTry == 2 || m_bCancel || m_bGone) {
        break;
      }
      for (int i = 0; i < 7 * (iTry + 1) && !m_bCancel; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
    return m_bCancel ? (m_LastResult = Result::Cancelled) : m_LastResult;
  }

  Result RequestOnce(
      const std::string& sRange, std::uint64_t iExpected, bool bShowProgress) {
    ++m_iRequests;
    ix::HttpRequestArgsPtr args = m_Client.createRequest(m_sUrl, "GET");
    args->compress = false;
    args->connectTimeout = 20;
    args->transferTimeout = 3600;
    args->followRedirects = m_bFollow;
    args->extraHeaders["User-Agent"] = NETWORK->GetUserAgent();
    args->extraHeaders["Range"] = sRange;

    std::string sBody;
    bool bTooMuch = false;
    const std::uint64_t iGotBefore = bShowProgress ? m_pGot->load() : 0;
    ix::HttpRequestArgs* pArgs = args.get();
    args->onChunkCallback = [&, pArgs](const std::string& sData) {
      sBody += sData;
      if (bShowProgress) {
        *m_pGot = iGotBefore + sBody.size();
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
      if (m_bCancel) {
        pArgs->cancel = true;
      }
      return !m_bCancel && !bTooMuch;
    };

    const ix::HttpResponsePtr response =
        m_Client.request(m_sUrl, "GET", std::string(), args);
    const auto Fail = [&](const std::string& s) {
      m_sError = s;
      if (bShowProgress) {
        *m_pGot = iGotBefore;
      }
      return Result::Error;
    };
    if (m_bCancel) {
      return Result::Cancelled;
    }
    const auto GetHeader = [&](const char* szName) {
      const auto it = response->headers.find(szName);
      return it == response->headers.end() ? std::string() : it->second;
    };
    const int iStatus = response->statusCode;
    if (!m_bFollow && iStatus >= 301 && iStatus <= 308 && iStatus != 304) {
      m_sMovedTo = ResolveLocation(m_sUrl, GetHeader("Location"));
      if (!m_sMovedTo.empty()) {
        return Result::Moved;
      }
      m_bGone = true;
      return Fail("status " + std::to_string(iStatus));
    }
    if (iStatus == 200 || iStatus == 206) {
      if (Lower(GetHeader("Content-Type")).find("text/html") !=
          std::string::npos) {
        return Result::Page;
      }
    }
    if (bTooMuch || iStatus == 200 || iStatus == 416) {
      const std::uint64_t iWhole =
          std::strtoull(GetHeader("Content-Length").c_str(), nullptr, 10);
      if (iStatus == 200) {
        m_iWholeSize = iWhole;
        // So small that it came as a whole.
        if (!bTooMuch && response->errorCode == ix::HttpErrorCode::Ok &&
            m_iSize == 0 && !sBody.empty() &&
            (iWhole == 0 || iWhole == sBody.size())) {
          m_iSize = sBody.size();
          m_Pieces[0] = std::move(sBody);
          return Result::Ok;
        }
      }
      return Result::NoRanges;
    }
    if (iStatus != 206) {
      // Asking again doesn't help.
      m_bGone = iStatus == 401 || iStatus == 403 || iStatus == 404 ||
                iStatus == 410 || iStatus == 429;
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
    // In a small file, a longer piece that starts here can be there already.
    std::string& sPiece = m_Pieces[iFrom];
    if (sBody.size() > sPiece.size()) {
      sPiece = std::move(sBody);
    }
    return Result::Ok;
  }

  std::string m_sUrl;
  ix::HttpClient m_Client;
  const std::atomic<bool>& m_bCancel;
  std::atomic<std::uint64_t>* const m_pGot;
  const bool m_bFollow;
  bool m_bGone = false;
  std::string m_sMovedTo;
  std::uint64_t m_iWholeSize = 0;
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

/* The folder of the song, with a slash at the end. Empty if it isn't found. */
std::string FindSong(
    mz_zip_archive& zip, const RemoteFile& file,
    const std::vector<Entry>& vEntries, const Job& job) {
  if (!job.sFolder.empty()) {
    const bool bThere =
        std::any_of(vEntries.begin(), vEntries.end(), [&](const Entry& e) {
          return e.sName.compare(0, job.sFolder.size(), job.sFolder) == 0;
        });
    return bThere ? job.sFolder : std::string();
  }
  const std::string sTitle = Plain(job.sTitle), sArtist = Plain(job.sArtist);
  // The site cuts long titles off: "A very long ti..."
  const bool bCut = job.sTitle.size() > 60 &&
                    job.sTitle.compare(job.sTitle.size() - 3, 3, "...") == 0;
  const auto IsTitle = [&](const std::string& s) {
    return s == sTitle || (bCut && s.compare(0, sTitle.size(), sTitle) == 0);
  };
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
    if (!IsTitle(sHere) && !IsTitle(sHere + Plain(GetTag(sText, "SUBTITLE")))) {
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
  RemoteFile file(job.sUrl, g_bCancel, &g_iGot, true);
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

/* Looks at files on sites: what is in this zip file, and what does one of its
 * files say? Only the last question counts, as players move on quickly. */
class Looker {
 public:
  struct Answer {
    std::string sState = "idle", sInfo;
    std::uint64_t iSize = 0;
    std::vector<std::string> vNames;
    std::string sText;
  };

  void Ask(const std::string& sUrl, const std::string& sFile) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Question = {sUrl, sFile};
    m_bWaiting = true;
    m_bCancel = true;
    m_Answer = Answer();
    m_Answer.sState = "running";
    if (!m_Thread.joinable()) {
      m_bQuit = false;
      m_Thread = std::thread([this]() { Run(); });
    }
    m_Wake.notify_one();
  }

  void Stop() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_bWaiting = false;
    m_bCancel = true;
    m_Answer = Answer();
  }

  Answer Get() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Answer;
  }

  std::string GetState() {
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Answer.sState;
  }

  void Shutdown() {
    {
      std::lock_guard<std::mutex> lock(m_Mutex);
      m_bQuit = true;
      m_bCancel = true;
      m_Wake.notify_one();
    }
    if (m_Thread.joinable()) {
      m_Thread.join();
    }
  }

 private:
  struct Question {
    std::string sUrl, sFile;
  };

  void Run() {
    while (true) {
      Question q;
      {
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Wake.wait(lock, [this]() { return m_bQuit || m_bWaiting; });
        if (m_bQuit) {
          break;
        }
        q = m_Question;
        m_bWaiting = false;
        m_bCancel = false;
      }
      Answer answer = Find(q);
      std::lock_guard<std::mutex> lock(m_Mutex);
      // Stopped, or asked something else in the meantime.
      if (!m_bCancel) {
        m_Answer = std::move(answer);
      }
    }
    Close();
  }

  void Close() {
    if (m_pFile != nullptr) {
      mz_zip_reader_end(&m_Zip);
      m_pFile.reset();
    }
    m_sUrl.clear();
    m_Files.clear();
  }

  static Answer Because(const RemoteFile& file) {
    Answer a;
    switch (file.GetLastResult()) {
      case Result::NoRanges:
        a.sState = "whole";
        a.iSize = file.GetWholeSize();
        break;
      case Result::Page:
        a.sState = "page";
        break;
      case Result::Moved:
        a.sState = "moved";
        a.sInfo = file.GetMovedTo();
        break;
      case Result::Cancelled:
        a.sState = "idle";
        break;
      case Result::Error:
        a.sState = "failed";
        a.sInfo = file.GetError();
        break;
      case Result::Ok:
        a.sState = "notzip";
        a.iSize = file.GetSize();
        break;
    }
    return a;
  }

  Answer Find(const Question& q) {
    if (q.sUrl != m_sUrl) {
      Close();
      auto pFile =
          std::make_unique<RemoteFile>(q.sUrl, m_bCancel, nullptr, false);
      if (pFile->Open() != Result::Ok) {
        return Because(*pFile);
      }
      m_Zip = {};
      m_Zip.m_pRead = RemoteFile::Read;
      m_Zip.m_pIO_opaque = pFile.get();
      if (!mz_zip_reader_init(&m_Zip, pFile->GetSize(), 0)) {
        mz_zip_reader_end(&m_Zip);
        return Because(*pFile);
      }
      m_pFile = std::move(pFile);
      m_sUrl = q.sUrl;
      for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&m_Zip); ++i) {
        mz_zip_archive_file_stat info;
        if (mz_zip_reader_file_stat(&m_Zip, i, &info) && !info.m_is_directory) {
          std::string sName(info.m_filename);
          std::replace(sName.begin(), sName.end(), '\\', '/');
          m_Files.emplace_back(sName, i);
        }
      }
    }
    Answer a;
    a.iSize = m_pFile->GetSize();
    if (q.sFile.empty()) {
      a.sState = "list";
      for (const auto& file : m_Files) {
        a.vNames.push_back(file.first);
      }
      return a;
    }
    m_pFile->ForgetNumRequests();
    for (const auto& file : m_Files) {
      if (file.first != q.sFile) {
        continue;
      }
      mz_zip_archive_file_stat info;
      if (!mz_zip_reader_file_stat(&m_Zip, file.second, &info) ||
          info.m_uncomp_size > kLargestText) {
        break;
      }
      a.sText.resize(static_cast<size_t>(info.m_uncomp_size));
      if (a.sText.empty() ||
          mz_zip_reader_extract_to_mem(
              &m_Zip, file.second, a.sText.data(), a.sText.size(), 0)) {
        a.sState = "text";
        // Players look at many songs of a large pack.
        m_pFile->DropPieces();
        return a;
      }
      break;
    }
    a.sText.clear();
    a.sState = "failed";
    a.sInfo = "unreadable";
    m_pFile->DropPieces();
    return a;
  }

  std::mutex m_Mutex;
  std::condition_variable m_Wake;
  std::thread m_Thread;
  std::atomic<bool> m_bCancel{false};
  bool m_bQuit = false, m_bWaiting = false;
  Question m_Question;
  Answer m_Answer;

  // Only for the thread
  std::string m_sUrl;
  std::unique_ptr<RemoteFile> m_pFile;
  mz_zip_archive m_Zip = {};
  std::vector<std::pair<std::string, mz_uint>> m_Files;
};

// One for the player who looks around, and one for the downloads.
Looker g_Lookers[2];
}  // namespace

bool SongFetch::Start(
    const std::string& sUrl, const std::string& sTitle,
    const std::string& sArtist, const std::string& sTarget,
    const std::string& sFolder) {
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
  g_Thread =
      std::thread([job = Job{sUrl, sTitle, sArtist, sTarget, sFolder}]() {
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
  for (Looker& looker : g_Lookers) {
    looker.Shutdown();
  }
}

// lua start
namespace {
// Start(url, title, artist, "/Songs/Some pack"[, "Folder/in/the zip/"]) ->
// false if it can't
int Start(lua_State* L) {
  lua_pushboolean(
      L, SongFetch::Start(
             SArg(1), SArg(2), SArg(3), SArg(4), luaL_optstring(L, 5, "")));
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

Looker& GetLooker(lua_State* L) {
  const int i = IArg(1);
  if (i < 1 || i > 2) {
    luaL_error(L, "there are only 1 and 2");
  }
  return g_Lookers[i == 2 ? 1 : 0];
}
// Look(1 or 2, url[, file in the zip]) -> false if this site isn't allowed.
// Replaces what this one was looking for before.
int Look(lua_State* L) {
  Looker& looker = GetLooker(L);
  const std::string sUrl = SArg(2), sFile = luaL_optstring(L, 3, "");
  const bool bAllowed = NETWORK != nullptr && NETWORK->IsUrlAllowed(sUrl);
  if (bAllowed) {
    looker.Ask(sUrl, sFile);
  }
  lua_pushboolean(L, bAllowed);
  return 1;
}
int StopLook(lua_State* L) {
  GetLooker(L).Stop();
  return 0;
}
// GetLook(1 or 2) -> state, info, size, data
//   "idle"    "running"
//   "moved"   info: where to. It isn't followed, so that Lua can have a look.
//   "list"    size: of the zip file, data: names of all files
//   "text"    data: what is in the file
//   "whole"   the site can only send the whole file, size: how much, or 0
//   "page"    it is a web page        "notzip"  it is another kind of file
//   "failed"  info: why
int GetLook(lua_State* L) {
  Looker& looker = GetLooker(L);
  const std::string sState = looker.GetState();
  if (sState == "idle" || sState == "running") {
    lua_pushstring(L, sState.c_str());
    return 1;
  }
  const Looker::Answer a = looker.Get();
  lua_pushstring(L, a.sState.c_str());
  lua_pushstring(L, a.sInfo.c_str());
  lua_pushnumber(L, static_cast<lua_Number>(a.iSize));
  if (a.sState == "list") {
    lua_createtable(L, static_cast<int>(a.vNames.size()), 0);
    for (size_t i = 0; i < a.vNames.size(); ++i) {
      lua_pushlstring(L, a.vNames[i].data(), a.vNames[i].size());
      lua_rawseti(L, -2, static_cast<int>(i) + 1);
    }
  } else {
    lua_pushlstring(L, a.sText.data(), a.sText.size());
  }
  return 4;
}

const luaL_Reg SongFetchTable[] = {LIST_METHOD(Start),     LIST_METHOD(Cancel),
                                   LIST_METHOD(GetStatus), LIST_METHOD(Look),
                                   LIST_METHOD(StopLook),  LIST_METHOD(GetLook),
                                   {nullptr, nullptr}};
}  // namespace

LUA_REGISTER_NAMESPACE(SongFetch)
