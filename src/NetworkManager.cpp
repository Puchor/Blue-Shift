#include "NetworkManager.h"

#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXUrlParser.h>
#include <ixwebsocket/IXWebSocket.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EnumHelper.h"
#include "LuaManager.h"
#include "Preference.h"
#include "ProductInfo.h"
#include "RageFile.h"
#include "RageFileManager.h"
#include "RageLog.h"
#include "RageTimer.h"
#include "RageUtil.h"
#include "SpecialFiles.h"
#include "StdString.h"
#include "ixwebsocket/IXHttp.h"
#include "ixwebsocket/IXWebSocketHttpHeaders.h"
#include "ixwebsocket/IXWebSocketMessage.h"
#include "ixwebsocket/IXWebSocketMessageType.h"
#include "ver.h"

NetworkManager* NETWORK =
    nullptr;  // global and accessible from anywhere in our program

Preference<bool> NetworkManager::httpEnabled(
    "HttpEnabled", true, nullptr, PreferenceType::Immutable);
static const char* const DEFAULT_HOSTS =
    "*.groovestats.com,*.itgmania.com,"
    "stepmaniaonline.net,*.stepmaniaonline.net,"
    "zenius-i-vanisher.com,*.zenius-i-vanisher.com,duckduckgo.com,"
    "musicbrainz.org,"
    "api.github.com,github.com,codeload.github.com,*.githubusercontent.com,"
    // The list of packs on itgpacks.com, and where most of them are
    "itgpacks.com,docs.google.com,drive.google.com,"
    "drive.usercontent.google.com,*.dropbox.com,*.dropboxusercontent.com,"
    "bit.ly,tinyurl.com,nnty.fun,omid.gg,snap.gg,zaneis.moe,"
    "staminanation.com,sims.globalnamespace.dev,download.clubfantastic.dance,"
    "bkirz-smh-3.s3.amazonaws.com,bkirz-smh-4.s3.amazonaws.com,"
    // These only open in a web browser
    "mega.nz,www.mediafire.com,1drv.ms,linktr.ee,fra.xtil.net,"
    "*.smrequests.com";
// What earlier versions wrote into the settings of players who never touched
// this.
static const char* const OLD_DEFAULT_HOSTS[] = {
    "*.groovestats.com,*.itgmania.com",
    "*.groovestats.com,*.itgmania.com,"
    "stepmaniaonline.net,*.stepmaniaonline.net,"
    "zenius-i-vanisher.com,*.zenius-i-vanisher.com,"
    "api.github.com,github.com,codeload.github.com,*.githubusercontent.com",
    "*.groovestats.com,*.itgmania.com,"
    "stepmaniaonline.net,*.stepmaniaonline.net,"
    "zenius-i-vanisher.com,*.zenius-i-vanisher.com,duckduckgo.com,"
    "musicbrainz.org,"
    "api.github.com,github.com,codeload.github.com,*.githubusercontent.com",
};
Preference<std::string> NetworkManager::httpAllowHosts(
    "HttpAllowHosts", DEFAULT_HOSTS, nullptr, PreferenceType::Immutable);

static const char* HttpErrorCodeNames[] = {
    "Blocked",
    "UnknownError",
    "FileError",
    "CannotConnect",
    "Timeout",
    "Gzip",
    "UrlMalformed",
    "CannotCreateSocket",
    "SendError",
    "ReadError",
    "CannotReadStatusLine",
    "MissingStatus",
    "HeaderParsingError",
    "MissingLocation",
    "TooManyRedirects",
    "ChunkReadError",
    "CannotReadBody",
    "Cancelled",
};
XToString(HttpErrorCode);
StringToX(HttpErrorCode);
LuaXType(HttpErrorCode);

static const char* WebSocketMessageTypeNames[] = {
    "Message",
    "Open",
    "Close",
    "Error",
};

static constexpr int kMaxMainThreadTasksPerUpdate = 32;
static constexpr float kMaxMainThreadTaskSecondsPerUpdate = 0.001f;

XToString(WebSocketMessageType);
StringToX(WebSocketMessageType);
LuaXType(WebSocketMessageType);

NetworkManager::NetworkManager() : httpClient(true), downloadClient(true) {
  ix::initNetSystem();

  for (const char* szOld : OLD_DEFAULT_HOSTS) {
    if (httpAllowHosts.Get() == szOld) {
      httpAllowHosts.Set(DEFAULT_HOSTS);
      break;
    }
  }

  // Register with Lua.
  {
    Lua* L = LUA->Get();
    this->PushSelf(L);
    lua_setglobal(L, "NETWORK");
    LUA->Release(L);
  }

  RageFile f;
  if (f.Open(SpecialFiles::CA_BUNDLE_PATH)) {
    std::string data;
    f.Read(data);
    f.Close();

    this->tlsOptions.caFile = data;
  } else {
    LOG->Warn(
        "Reading '%s' failed: %s", SpecialFiles::CA_BUNDLE_PATH.c_str(),
        f.GetError().c_str());
  }

  this->httpClient.setTLSOptions(this->tlsOptions);
  this->downloadClient.setTLSOptions(this->tlsOptions);

  this->ClearDownloads();

  this->httpWorker = std::thread(&NetworkManager::RunHttpWorker, this);
  this->webSocketWorker =
      std::thread(&NetworkManager::RunWebSocketWorker, this);
}

NetworkManager::~NetworkManager() {
  // Unregister with Lua.
  LUA->UnsetGlobal("NETWORK");

  this->StopWorkers();

  this->CloseAllWebSockets();

  // Set the status to uninitialized.
  ix::uninitNetSystem();
}

void NetworkManager::CloseAllWebSockets() {
  // Drop queued websocket starts so no new connections come up after cleanup.
  {
    std::lock_guard<std::mutex> lock(this->webSocketWorkerMutex);
    this->webSocketWorkerQueue = {};
  }

  // Stop all active websocket connections without aggressively clearing.
  std::vector<WebSocketHandlePtr> webSocketHandlesCopy;
  {
    std::lock_guard<std::mutex> lock(this->webSocketHandlesMutex);
    webSocketHandlesCopy = this->webSocketHandles;
  }

  for (auto& handle : webSocketHandlesCopy) {
    handle->webSocket.disableAutomaticReconnection();
    handle->webSocket.stop();
  }
}

void NetworkManager::RunHttpWorker() {
  while (true) {
    std::function<void()> task;

    {
      std::unique_lock<std::mutex> lock(this->httpWorkerMutex);
      this->httpWorkerCv.wait(lock, [this] {
        return this->shutdownWorkers.load() || !this->httpWorkerQueue.empty();
      });

      if (this->shutdownWorkers.load() && this->httpWorkerQueue.empty()) {
        return;
      }

      task = std::move(this->httpWorkerQueue.front());
      this->httpWorkerQueue.pop();
    }

    task();
  }
}

void NetworkManager::RunWebSocketWorker() {
  while (true) {
    std::function<void()> task;

    {
      std::unique_lock<std::mutex> lock(this->webSocketWorkerMutex);
      this->webSocketWorkerCv.wait(lock, [this] {
        return this->shutdownWorkers.load() ||
               !this->webSocketWorkerQueue.empty();
      });

      if (this->shutdownWorkers.load() && this->webSocketWorkerQueue.empty()) {
        return;
      }

      task = std::move(this->webSocketWorkerQueue.front());
      this->webSocketWorkerQueue.pop();
    }

    task();
  }
}

void NetworkManager::StopWorkers() {
  this->shutdownWorkers = true;

  {
    std::lock_guard<std::mutex> lock(this->httpWorkerMutex);
    for (const auto& weak : this->activeRequests) {
      if (auto request = weak.lock()) {
        request->cancel = true;
      }
    }
  }

  this->httpWorkerCv.notify_one();
  this->webSocketWorkerCv.notify_one();

  if (this->httpWorker.joinable()) {
    this->httpWorker.join();
  }

  if (this->webSocketWorker.joinable()) {
    this->webSocketWorker.join();
  }
}

void NetworkManager::EnqueueMainThreadTask(std::function<void()> task) {
  if (this->shutdownWorkers.load()) {
    return;
  }

  std::lock_guard<std::mutex> lock(this->mainThreadTaskMutex);
  this->mainThreadTaskQueue.push(std::move(task));
}

void NetworkManager::Update() {
  RageTimer timer;
  int tasksProcessed = 0;

  while (tasksProcessed < kMaxMainThreadTasksPerUpdate) {
    std::function<void()> task;
    {
      std::lock_guard<std::mutex> lock(this->mainThreadTaskMutex);
      if (this->mainThreadTaskQueue.empty()) {
        break;
      }

      task = std::move(this->mainThreadTaskQueue.front());
      this->mainThreadTaskQueue.pop();
    }

    task();
    ++tasksProcessed;

    if (timer.Ago() >= kMaxMainThreadTaskSecondsPerUpdate) {
      break;
    }
  }
}

bool NetworkManager::IsUrlAllowed(const std::string& url) {
  if (!this->httpEnabled.Get()) {
    return false;
  }

  std::string protocol;
  std::string host;
  std::string path;
  std::string query;
  int port;

  bool valid = ix::UrlParser::parse(url, protocol, host, path, query, port);

  if (!valid) {
    return false;
  }

  if (protocol != "http" && protocol != "https" && protocol != "ws" &&
      protocol != "wss") {
    return false;
  }

  MakeLower(host);

  std::string allowedHostsStr = this->httpAllowHosts.Get();
  MakeLower(allowedHostsStr);

  std::vector<std::string> allowedHosts;
  split(allowedHostsStr, ",", allowedHosts);

  for (const auto& allowedHost : allowedHosts) {
    // subdomain wildcards; ".domain" doesn't match "*.domain", but "a.domain"
    // does
    if (allowedHost.substr(0, 2) == "*." &&
        host.length() >= allowedHost.length()) {
      size_t pos = host.length() - allowedHost.length() + 1;
      if (host.substr(pos) == allowedHost.substr(1)) {
        return true;
      }
    }

    // literal match
    if (host == allowedHost) {
      return true;
    }
  }

  return false;
}

HttpRequestFuturePtr NetworkManager::HttpRequest(const HttpRequestArgs& args) {
  bool useDownloadClient = !args.downloadFile.empty();
  auto& client = useDownloadClient ? this->downloadClient : this->httpClient;
  auto downloadFile = std::make_shared<RageFile>();
  std::string downloadFilename;

  ix::HttpRequestArgsPtr req = client.createRequest(args.url, args.method);
  req->body = args.body;
  req->multipartBoundary = args.multipartBoundary;

  req->extraHeaders["User-Agent"] = this->GetUserAgent();
  for (const auto& entry : args.headers) {
    req->extraHeaders[entry.first] = entry.second;
  }

  if (!args.downloadFile.empty()) {
    downloadFilename = std::string("/Downloads/") + args.downloadFile;
    if (!downloadFile->Open(
            downloadFilename, RageFile::WRITE | RageFile::STREAMED)) {
      req->cancel = true;
    }

    std::weak_ptr<ix::HttpRequestArgs> weakReq = req;
    req->onChunkCallback = [downloadFile, weakReq](const std::string& data) {
      if (downloadFile->Write(data.c_str(), data.size()) < 0) {
        if (auto r = weakReq.lock()) {
          r->cancel = true;
        }
      }
    };

    // Don't timeout downloads by default. This value might be
    // overwritten below if a value is specified in the request.
    req->transferTimeout = INT_MAX;
  }

  if (args.connectTimeout > 0) {
    req->connectTimeout = args.connectTimeout;
  }

  if (args.transferTimeout > 0) {
    req->transferTimeout = args.transferTimeout;
  }

  if (args.onProgress || useDownloadClient) {
    // The library calls this over and over while it waits for data, and it does
    // not always notice that the other side is gone. So only pass on real
    // progress, and give up when nothing has arrived for a while.
    struct Progress {
      int current = -1;
      int64_t received = 0;
      std::chrono::steady_clock::time_point lastData;
      std::chrono::steady_clock::time_point lastReport;
    };
    auto progress = std::make_shared<Progress>();
    std::weak_ptr<ix::HttpRequestArgs> weakReq = req;
    auto onProgress = args.onProgress;
    req->onProgressCallback = [progress, weakReq, onProgress](
                                  int current, int total) {
      const auto now = std::chrono::steady_clock::now();
      if (current == progress->current) {
        if (now - progress->lastData > std::chrono::seconds(20)) {
          if (auto r = weakReq.lock()) {
            r->cancel = true;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
      }
      // These are 32 bit numbers, and packs can be larger than that. When the
      // size isn't known, they start over with every piece.
      const uint32_t added =
          static_cast<uint32_t>(current) -
          static_cast<uint32_t>(std::max(progress->current, 0));
      progress->received += added < 0x80000000u ? added : current;
      progress->current = current;
      progress->lastData = now;
      if (onProgress &&
          (current == total ||
           now - progress->lastReport > std::chrono::milliseconds(50))) {
        progress->lastReport = now;
        return onProgress(progress->received, static_cast<uint32_t>(total));
      }
      return true;
    };
  }

  {
    std::lock_guard<std::mutex> lock(this->httpWorkerMutex);
    this->activeRequests.erase(
        std::remove_if(
            this->activeRequests.begin(), this->activeRequests.end(),
            [](const std::weak_ptr<ix::HttpRequestArgs>& r) {
              return r.expired();
            }),
        this->activeRequests.end());
    this->activeRequests.push_back(req);
    this->httpWorkerQueue.push(
        [this, useDownloadClient, req, args, downloadFile, downloadFilename]() {
          if (this->shutdownWorkers.load()) {
            return;
          }

          auto& workerClient =
              useDownloadClient ? this->downloadClient : this->httpClient;

          workerClient.performRequest(
              req, [args, downloadFile,
                    downloadFilename](const ix::HttpResponsePtr& response) {
                if (!args.downloadFile.empty()) {
                  std::string error = downloadFile->GetError();
                  downloadFile->Close();

                  if (!error.empty()) {
                    std::string errorMessage = "could not write to " +
                                               downloadFile->GetPath() + ": " +
                                               error;
                    FILEMAN->Remove(downloadFilename);

                    // Whoever asked for the file has to know that it won't
                    // come.
                    if (args.onResponse) {
                      auto failed = std::make_shared<ix::HttpResponse>(
                          0, "", ix::HttpErrorCode::Cancelled,
                          ix::WebSocketHttpHeaders(), "", errorMessage);
                      args.onResponse(failed);
                    } else if (args.onFileError) {
                      args.onFileError(errorMessage);
                    }
                    return;
                  }
                }

                if (args.onResponse) {
                  args.onResponse(response);
                }
              });
        });
  }

  this->httpWorkerCv.notify_one();

  return std::make_shared<HttpRequestFuture>(req);
}

WebSocketHandlePtr NetworkManager::WebSocket(const WebSocketArgs& args) {
  auto handle = std::make_shared<WebSocketHandle>();
  handle->onClose = args.onClose;

  handle->webSocket.setUrl(args.url);
  handle->webSocket.setTLSOptions(this->tlsOptions);
  handle->webSocket.setOnMessageCallback(
      [onMessage = args.onMessage](const ix::WebSocketMessagePtr& msg) {
        if (onMessage) {
          onMessage(*msg);
        }
      });

  ix::WebSocketHttpHeaders headers;
  headers["User-Agent"] = this->GetUserAgent();
  for (const auto& entry : args.headers) {
    headers[entry.first] = entry.second;
  }
  handle->webSocket.setExtraHeaders(headers);

  if (args.handshakeTimeout > -1) {
    handle->webSocket.setHandshakeTimeout(args.handshakeTimeout);
  }

  if (args.pingInterval > -1) {
    handle->webSocket.setPingInterval(args.pingInterval);
  }

  if (args.automaticReconnect) {
    handle->webSocket.enableAutomaticReconnection();
  } else {
    handle->webSocket.disableAutomaticReconnection();
  }

  {
    std::lock_guard<std::mutex> lock(this->webSocketWorkerMutex);
    this->webSocketWorkerQueue.push([this, handle]() {
      if (this->shutdownWorkers.load()) {
        return;
      }

      handle->webSocket.start();
    });
  }

  this->webSocketWorkerCv.notify_one();

  {
    std::lock_guard<std::mutex> lock(this->webSocketHandlesMutex);
    webSocketHandles.push_back(handle);
  }

  return handle;
}

std::string NetworkManager::UrlEncode(const std::string& value) {
  return this->httpClient.urlEncode(value);
}

std::string NetworkManager::EncodeQueryParameters(
    const std::unordered_map<std::string, std::string>& query) {
  return this->httpClient.serializeHttpParameters(query);
}

std::string NetworkManager::GetUserAgent() {
  std::stringstream ss;
  ss << PRODUCT_FAMILY << "/" << product_version;
  return ss.str();
}

void NetworkManager::ClearDownloads() {
  std::vector<std::string> files;
  FILEMAN->GetDirListing("/Downloads/*", files, false, true);

  for (const auto& file : files) {
    if (FILEMAN->IsADirectory(file)) {
      FILEMAN->DeleteRecursive(file + "/");
    } else {
      FILEMAN->Remove(file);
    }
  }
}

int HttpRequestFuture::Collect(lua_State* L) {
  void* udata = luaL_checkudata(L, 1, "HttpRequestFuture");
  auto futptr = static_cast<HttpRequestFuturePtr*>(udata);
  futptr->~shared_ptr();
  return 0;
}

int HttpRequestFuture::Cancel(lua_State* L) {
  void* udata = luaL_checkudata(L, 1, "HttpRequestFuture");
  auto fut = *static_cast<HttpRequestFuturePtr*>(udata);
  fut->args->cancel = true;
  return 0;
}

WebSocketHandle::~WebSocketHandle() { webSocket.stop(); }

int WebSocketHandle::Collect(lua_State* L) {
  void* udata = luaL_checkudata(L, 1, "WebSocketHandle");
  auto handleptr = static_cast<WebSocketHandlePtr*>(udata);
  handleptr->~shared_ptr();
  return 0;
}

int WebSocketHandle::Close(lua_State* L) {
  void* udata = luaL_checkudata(L, 1, "WebSocketHandle");
  auto handle = *static_cast<WebSocketHandlePtr*>(udata);

  LUA->YieldLua();
  handle->webSocket.stop();
  LUA->UnyieldLua();

  if (handle->onClose) {
    handle->onClose();
  }

  return 1;
}

int WebSocketHandle::Send(lua_State* L) {
  void* udata = luaL_checkudata(L, 1, "WebSocketHandle");
  auto handle = *static_cast<WebSocketHandlePtr*>(udata);

  size_t len;
  const char* s = luaL_checklstring(L, 2, &len);
  std::string data(s, len);

  bool binary = lua_toboolean(L, 3);

  auto info = handle->webSocket.send(data, binary);

  lua_pushboolean(L, info.success);
  return 1;
}

// lua start
#include "LuaBinding.h"

static void registerHttpRequestMetatable(lua_State* L) {
  const luaL_Reg HttpRequest_meta[] = {
      {"__gc", HttpRequestFuture::Collect},
      {"Cancel", HttpRequestFuture::Cancel},
      {NULL, NULL},
  };

  luaL_newmetatable(L, "HttpRequestFuture");
  luaL_register(L, NULL, HttpRequest_meta);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
}

REGISTER_WITH_LUA_FUNCTION(registerHttpRequestMetatable)

static void registerWebSocketMetatable(lua_State* L) {
  const luaL_Reg WebSocket_meta[] = {
      {"__gc", WebSocketHandle::Collect},
      {"Close", WebSocketHandle::Close},
      {"Send", WebSocketHandle::Send},
      {NULL, NULL},
  };

  luaL_newmetatable(L, "WebSocketHandle");
  luaL_register(L, NULL, WebSocket_meta);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
}

REGISTER_WITH_LUA_FUNCTION(registerWebSocketMetatable)

/** @brief Allow Lua to have access to the NetworkManager. */
class LunaNetworkManager : public Luna<NetworkManager> {
 public:
  static int IsUrlAllowed(T* p, lua_State* L) {
    std::string url = SArg(1);

    lua_pushboolean(L, p->IsUrlAllowed(url));
    return 1;
  }

  static int HttpRequest(T* p, lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    HttpRequestArgs args;
    int onProgressRef = LUA_NOREF;
    int onResponseRef = LUA_NOREF;

    lua_getfield(L, 1, "url");
    if (lua_isnil(L, -1)) {
      luaL_error(L, "url is required");
    } else if (lua_isstring(L, -1)) {
      args.url = lua_tostring(L, -1);
    } else {
      luaL_error(L, "url must be a string");
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "method");
    if (!lua_isnil(L, -1)) {
      if (lua_isstring(L, -1)) {
        std::string method = lua_tostring(L, -1);

        std::vector<std::string> supported_methods{"GET",   "POST",   "PUT",
                                                   "PATCH", "DELETE", "HEAD"};
        if (std::find(
                supported_methods.begin(), supported_methods.end(), method) ==
            supported_methods.end()) {
          luaL_error(L, "unknown method: '%s'", method.c_str());
        }

        args.method = method;
      } else {
        luaL_error(L, "method must be a string");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "body");
    if (!lua_isnil(L, -1)) {
      if (lua_isstring(L, -1)) {
        size_t len;
        const char* s = lua_tolstring(L, -1, &len);
        args.body = std::string(s, len);
      } else {
        luaL_error(L, "body must be a string");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "multipartBoundary");
    if (!lua_isnil(L, -1)) {
      if (lua_isstring(L, -1)) {
        size_t len;
        const char* s = lua_tolstring(L, -1, &len);
        args.multipartBoundary = std::string(s, len);
      } else {
        luaL_error(L, "multipartBoundary must be a string");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "headers");
    if (!lua_isnil(L, -1)) {
      if (lua_istable(L, -1)) {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
          if (!lua_isstring(L, -2)) {
            luaL_error(L, "header keys must be strings");
          }

          if (!lua_isstring(L, -1)) {
            luaL_error(L, "header values must be strings");
          }

          std::string key = lua_tostring(L, -2);
          std::string value = lua_tostring(L, -1);

          args.headers[key] = value;

          lua_pop(L, 1);
        }
      } else {
        luaL_error(L, "headers must be a table");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "connectTimeout");
    if (!lua_isnil(L, -1)) {
      if (lua_isnumber(L, -1)) {
        args.connectTimeout = lua_tointeger(L, -1);
      } else {
        luaL_error(L, "connectTimeout must be an integer");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "transferTimeout");
    if (!lua_isnil(L, -1)) {
      if (lua_isnumber(L, -1)) {
        args.transferTimeout = lua_tointeger(L, -1);
      } else {
        luaL_error(L, "transferTimeout must be an integer");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "downloadFile");
    if (!lua_isnil(L, -1)) {
      if (lua_isstring(L, -1)) {
        args.downloadFile = lua_tostring(L, -1);
      } else {
        luaL_error(L, "downloadFile must be a string");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "onProgress");
    if (!lua_isnil(L, -1)) {
      if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, -1);
        onProgressRef = luaL_ref(L, LUA_REGISTRYINDEX);

        args.onProgress = [p, onProgressRef](int64_t current, int64_t total) {
          p->EnqueueMainThreadTask([current, total, onProgressRef]() {
            Lua* L = LUA->Get();
            handleProgress(L, current, total, onProgressRef);
            LUA->Release(L);
          });

          return true;
        };
      } else {
        luaL_error(L, "onProgress must be a function");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "onResponse");
    if (!lua_isnil(L, -1)) {
      if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, -1);
        onResponseRef = luaL_ref(L, LUA_REGISTRYINDEX);
      } else {
        luaL_unref(L, LUA_REGISTRYINDEX, onProgressRef);
        luaL_error(L, "onResponse must be a function");
      }
    }
    lua_pop(L, 1);

    args.onFileError = [p, onProgressRef,
                        onResponseRef](const std::string& errorMessage) {
      p->EnqueueMainThreadTask([errorMessage, onProgressRef, onResponseRef]() {
        Lua* L = LUA->Get();

        luaL_unref(L, LUA_REGISTRYINDEX, onProgressRef);

        if (onResponseRef != LUA_NOREF) {
          handleFileError(L, errorMessage, onResponseRef);
        }

        LUA->Release(L);
      });
    };

    args.onResponse = [p, onProgressRef,
                       onResponseRef](const ix::HttpResponsePtr& response) {
      p->EnqueueMainThreadTask([response, onProgressRef, onResponseRef]() {
        Lua* L = LUA->Get();

        luaL_unref(L, LUA_REGISTRYINDEX, onProgressRef);

        if (onResponseRef != LUA_NOREF) {
          handleHttpResponse(L, response, onResponseRef);
        }

        LUA->Release(L);
      });
    };

    if (p->IsUrlAllowed(args.url)) {
      auto fut = p->HttpRequest(args);

      void* vp = lua_newuserdata(L, sizeof(std::shared_ptr<HttpRequestFuture>));
      new (vp) std::shared_ptr<::HttpRequestFuture>(fut);
      luaL_getmetatable(L, "HttpRequestFuture");
      lua_setmetatable(L, -2);
      return 1;
    } else {
      LOG->Warn("blocked access to %s", args.url.c_str());
      luaL_unref(L, LUA_REGISTRYINDEX, onProgressRef);
      if (onResponseRef != LUA_NOREF) {
        handleUrlForbidden(L, args.url, onResponseRef);
      }
      return 0;
    }
  }

  static int WebSocket(T* p, lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    WebSocketArgs args;
    int onMessageRef = LUA_NOREF;

    lua_getfield(L, 1, "url");
    if (lua_isnil(L, -1)) {
      luaL_error(L, "url is required");
    } else if (lua_isstring(L, -1)) {
      args.url = lua_tostring(L, -1);
    } else {
      luaL_error(L, "url must be a string");
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "headers");
    if (!lua_isnil(L, -1)) {
      if (lua_istable(L, -1)) {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
          if (!lua_isstring(L, -2)) {
            luaL_error(L, "header keys must be strings");
          }

          if (!lua_isstring(L, -1)) {
            luaL_error(L, "header values must be strings");
          }

          std::string key = lua_tostring(L, -2);
          std::string value = lua_tostring(L, -1);

          args.headers[key] = value;

          lua_pop(L, 1);
        }
      } else {
        luaL_error(L, "headers must be a table");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "handshakeTimeout");
    if (!lua_isnil(L, -1)) {
      if (lua_isnumber(L, -1)) {
        args.handshakeTimeout = lua_tointeger(L, -1);
      } else {
        luaL_error(L, "handshakeTimeout must be an integer");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "pingInterval");
    if (!lua_isnil(L, -1)) {
      if (lua_isnumber(L, -1)) {
        args.pingInterval = lua_tointeger(L, -1);
      } else {
        luaL_error(L, "pingInterval must be an integer");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "automaticReconnect");
    if (!lua_isnil(L, -1)) {
      if (lua_isboolean(L, -1)) {
        args.automaticReconnect = lua_toboolean(L, -1);
      } else {
        luaL_error(L, "automaticReconnect must be a boolean");
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "onMessage");
    if (!lua_isnil(L, -1)) {
      if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, -1);
        onMessageRef = luaL_ref(L, LUA_REGISTRYINDEX);
      } else {
        luaL_error(L, "onMessage must be a function");
      }
    }
    lua_pop(L, 1);

    args.onMessage = [p, onMessageRef](const ix::WebSocketMessage& msg) {
      ix::WebSocketMessageType type = msg.type;
      std::string data = msg.str;
      ix::WebSocketErrorInfo errorInfo = msg.errorInfo;
      ix::WebSocketOpenInfo openInfo = msg.openInfo;
      ix::WebSocketCloseInfo closeInfo = msg.closeInfo;
      bool binary = msg.binary;

      p->EnqueueMainThreadTask(
          [type, data, errorInfo, openInfo, closeInfo, binary, onMessageRef]() {
            Lua* L = LUA->Get();

            if (onMessageRef != LUA_NOREF) {
              handleMessage(
                  L, type, data, errorInfo, openInfo, closeInfo, binary,
                  onMessageRef);
            }

            LUA->Release(L);
          });
    };

    args.onClose = [p, onMessageRef]() {
      p->EnqueueMainThreadTask([onMessageRef]() {
        Lua* L = LUA->Get();

        if (onMessageRef != LUA_NOREF) {
          luaL_unref(L, LUA_REGISTRYINDEX, onMessageRef);
        }

        LUA->Release(L);
      });
    };

    if (p->IsUrlAllowed(args.url)) {
      auto handle = p->WebSocket(args);

      void* vp = lua_newuserdata(L, sizeof(std::shared_ptr<WebSocketHandle>));
      new (vp) std::shared_ptr<::WebSocketHandle>(handle);
      luaL_getmetatable(L, "WebSocketHandle");
      lua_setmetatable(L, -2);
      return 1;
    } else {
      LOG->Warn("blocked access to %s", args.url.c_str());
      if (onMessageRef != LUA_NOREF) {
        handleWebSocketUrlForbidden(L, args.url, onMessageRef);
      }
      return 0;
    }
  }

  static int UrlEncode(T* p, lua_State* L) {
    std::string url = SArg(1);

    std::string encoded = p->UrlEncode(url);

    lua_pushstring(L, encoded.c_str());
    return 1;
  }

  static int EncodeQueryParameters(T* p, lua_State* L) {
    std::unordered_map<std::string, std::string> query;

    if (lua_istable(L, 1)) {
      lua_pushnil(L);
      while (lua_next(L, -2) != 0) {
        if (!lua_isstring(L, -2)) {
          luaL_error(L, "parameter keys must be strings");
        }

        if (!lua_isstring(L, -1)) {
          luaL_error(L, "parameter values must be strings");
        }

        std::string key = lua_tostring(L, -2);
        std::string value = lua_tostring(L, -1);

        query[key] = value;

        lua_pop(L, 1);
      }
    } else {
      luaL_error(L, "query must be a table");
    }

    std::string encoded = p->EncodeQueryParameters(query);

    lua_pushstring(L, encoded.c_str());
    return 1;
  }

  LunaNetworkManager() {
    ADD_METHOD(IsUrlAllowed);
    ADD_METHOD(HttpRequest);
    ADD_METHOD(WebSocket);
    ADD_METHOD(UrlEncode);
    ADD_METHOD(EncodeQueryParameters);
  }

 private:
  static void handleUrlForbidden(Lua* L, std::string& url, int onResponseRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onResponseRef);
    luaL_unref(L, LUA_REGISTRYINDEX, onResponseRef);

    lua_newtable(L);

    LuaHelpers::Push(L, HttpErrorCode_Blocked);
    lua_setfield(L, -2, "error");

    lua_pushfstring(L, "access to %s is not allowed", url.c_str());
    lua_setfield(L, -2, "errorMessage");

    std::string error = "Lua error in HTTP response handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 1, 0, true);
  }

  static void handleFileError(
      Lua* L, const std::string& errorMessage, int onResponseRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onResponseRef);
    luaL_unref(L, LUA_REGISTRYINDEX, onResponseRef);

    lua_newtable(L);

    LuaHelpers::Push(L, HttpErrorCode_FileError);
    lua_setfield(L, -2, "error");

    lua_pushstring(L, errorMessage.c_str());
    lua_setfield(L, -2, "errorMessage");

    std::string error = "Lua error in HTTP response handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 1, 0, true);
  }

  static void handleHttpResponse(
      Lua* L, const ix::HttpResponsePtr& response, int onResponseRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onResponseRef);
    luaL_unref(L, LUA_REGISTRYINDEX, onResponseRef);

    lua_newtable(L);

    switch (response->errorCode) {
      case ix::HttpErrorCode::Ok:
        lua_pushnil(L);
        break;
      case ix::HttpErrorCode::CannotConnect:
        LuaHelpers::Push(L, HttpErrorCode_CannotConnect);
        break;
      case ix::HttpErrorCode::Timeout:
        LuaHelpers::Push(L, HttpErrorCode_Timeout);
        break;
      case ix::HttpErrorCode::Gzip:
        LuaHelpers::Push(L, HttpErrorCode_Gzip);
        break;
      case ix::HttpErrorCode::UrlMalformed:
        LuaHelpers::Push(L, HttpErrorCode_UrlMalformed);
        break;
      case ix::HttpErrorCode::CannotCreateSocket:
        LuaHelpers::Push(L, HttpErrorCode_CannotCreateSocket);
        break;
      case ix::HttpErrorCode::SendError:
        LuaHelpers::Push(L, HttpErrorCode_SendError);
        break;
      case ix::HttpErrorCode::ReadError:
        LuaHelpers::Push(L, HttpErrorCode_ReadError);
        break;
      case ix::HttpErrorCode::CannotReadStatusLine:
        LuaHelpers::Push(L, HttpErrorCode_CannotReadStatusLine);
        break;
      case ix::HttpErrorCode::MissingStatus:
        LuaHelpers::Push(L, HttpErrorCode_MissingStatus);
        break;
      case ix::HttpErrorCode::HeaderParsingError:
        LuaHelpers::Push(L, HttpErrorCode_HeaderParsingError);
        break;
      case ix::HttpErrorCode::MissingLocation:
        LuaHelpers::Push(L, HttpErrorCode_MissingLocation);
        break;
      case ix::HttpErrorCode::TooManyRedirects:
        LuaHelpers::Push(L, HttpErrorCode_TooManyRedirects);
        break;
      case ix::HttpErrorCode::ChunkReadError:
        LuaHelpers::Push(L, HttpErrorCode_ChunkReadError);
        break;
      case ix::HttpErrorCode::CannotReadBody:
        LuaHelpers::Push(L, HttpErrorCode_CannotReadBody);
        break;
      case ix::HttpErrorCode::Cancelled:
        LuaHelpers::Push(L, HttpErrorCode_Cancelled);
        break;
      default:
        LuaHelpers::Push(L, HttpErrorCode_UnknownError);
        break;
    }
    lua_setfield(L, -2, "error");

    if (response->errorMsg == "") {
      lua_pushnil(L);
    } else {
      lua_pushstring(L, response->errorMsg.c_str());
    }
    lua_setfield(L, -2, "errorMessage");

    lua_pushinteger(L, response->statusCode);
    lua_setfield(L, -2, "statusCode");

    lua_newtable(L);
    for (const auto& entry : response->headers) {
      lua_pushstring(L, entry.second.c_str());
      lua_setfield(L, -2, entry.first.c_str());
    }
    lua_setfield(L, -2, "headers");

    lua_pushlstring(L, response->body.c_str(), response->body.length());
    lua_setfield(L, -2, "body");

    lua_pushnumber(L, response->uploadSize);
    lua_setfield(L, -2, "uploadSize");

    lua_pushnumber(L, response->downloadSize);
    lua_setfield(L, -2, "downloadSize");

    std::string error = "Lua error in HTTP response handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 1, 0, true);
  }

  static void handleProgress(
      Lua* L, int64_t current, int64_t total, int onProgressRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onProgressRef);
    lua_pushnumber(L, static_cast<lua_Number>(current));
    lua_pushnumber(L, static_cast<lua_Number>(total));

    std::string error = "Lua error in HTTP progress handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 2, 0, true);
  }

  static void handleWebSocketUrlForbidden(
      Lua* L, std::string& url, int onMessageRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onMessageRef);
    luaL_unref(L, LUA_REGISTRYINDEX, onMessageRef);

    lua_newtable(L);

    LuaHelpers::Push(L, WebSocketMessageType_Error);
    lua_setfield(L, -2, "type");

    lua_pushfstring(L, "access to %s is not allowed", url.c_str());
    lua_setfield(L, -2, "reason");

    std::string error = "Lua error in WebSocket message handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 1, 0, true);
  }

  static void handleMessage(
      Lua* L, ix::WebSocketMessageType type, const std::string& data,
      const ix::WebSocketErrorInfo& errorInfo,
      const ix::WebSocketOpenInfo& openInfo,
      const ix::WebSocketCloseInfo& closeInfo, bool binary, int onMessageRef) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, onMessageRef);

    lua_newtable(L);

    switch (type) {
      case ix::WebSocketMessageType::Message:
        LuaHelpers::Push(L, WebSocketMessageType_Message);
        lua_setfield(L, -2, "type");

        lua_pushlstring(L, data.c_str(), data.length());
        lua_setfield(L, -2, "data");

        lua_pushboolean(L, binary);
        lua_setfield(L, -2, "binary");
        break;
      case ix::WebSocketMessageType::Open:
        LuaHelpers::Push(L, WebSocketMessageType_Open);
        lua_setfield(L, -2, "type");

        lua_pushstring(L, openInfo.uri.c_str());
        lua_setfield(L, -2, "uri");

        lua_newtable(L);
        for (const auto& entry : openInfo.headers) {
          lua_pushstring(L, entry.second.c_str());
          lua_setfield(L, -2, entry.first.c_str());
        }
        lua_setfield(L, -2, "headers");

        lua_pushstring(L, openInfo.protocol.c_str());
        lua_setfield(L, -2, "protocol");
        break;
      case ix::WebSocketMessageType::Close:
        LuaHelpers::Push(L, WebSocketMessageType_Close);
        lua_setfield(L, -2, "type");

        lua_pushstring(L, closeInfo.reason.c_str());
        lua_setfield(L, -2, "reason");

        lua_pushboolean(L, closeInfo.remote);
        lua_setfield(L, -2, "remote");
        break;
      case ix::WebSocketMessageType::Error:
        LuaHelpers::Push(L, WebSocketMessageType_Error);
        lua_setfield(L, -2, "type");

        lua_pushinteger(L, errorInfo.retries);
        lua_setfield(L, -2, "retries");

        lua_pushnumber(L, errorInfo.wait_time);
        lua_setfield(L, -2, "waitTime");

        if (errorInfo.http_status > 0) {
          lua_pushinteger(L, errorInfo.http_status);
        } else {
          lua_pushnil(L);
        }
        lua_setfield(L, -2, "httpStatusCode");

        lua_pushstring(L, errorInfo.reason.c_str());
        lua_setfield(L, -2, "reason");

        lua_pushboolean(L, errorInfo.decompressionError);
        lua_setfield(L, -2, "decompressionError");
        break;
      case ix::WebSocketMessageType::Ping:
      case ix::WebSocketMessageType::Pong:
      case ix::WebSocketMessageType::Fragment:
      default:
        lua_pop(L, 2);
        return;
    }

    std::string error = "Lua error in WebSocket message handler: ";
    LuaHelpers::RunScriptOnStack(L, error, 1, 0, true);
  }
};

LUA_REGISTER_CLASS(NetworkManager)
// lua end

/*
 * (c) 2021 Martin Natano
 * All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, and/or sell copies of the Software, and to permit persons to
 * whom the Software is furnished to do so, provided that the above
 * copyright notice(s) and this permission notice appear in all copies of
 * the Software and that both the above copyright notice(s) and this
 * permission notice appear in supporting documentation.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
 * THIRD PARTY RIGHTS. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS
 * INCLUDED IN THIS NOTICE BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT
 * OR CONSEQUENTIAL DAMAGES, OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */
