#include "WebDAVHandler.h"

#include <Arduino.h>
#include <BookKey.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SdCardFontSystem.h>
#ifndef SIMULATOR
#include <lwip/sockets.h>
#endif
#include <strings.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

#include "CrossPointSettings.h"
#include "CrossPointWebServer.h"
#include "HttpRange.h"
#include "ProtectedPaths.h"
#include "SerialRemote.h"
#include "activities/boot_sleep/ImageFolderIndex.h"
#include "util/BookCacheUtils.h"
#include "util/DaylightSaving.h"

namespace {
// FAT has no atomic replace. Park the old file as <dst>.davold, move the new
// one in, then drop the parked copy; a failed move puts the old file back, so
// an SD error between the two steps never loses both copies.
bool replaceFile(const String& srcPath, const String& dstPath, const bool dstExists) {
  const String oldPath = dstPath + ".davold";
  if (dstExists) {
    Storage.remove(oldPath.c_str());
    if (!Storage.rename(dstPath.c_str(), oldPath.c_str())) return false;
  }
  if (Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    if (dstExists) Storage.remove(oldPath.c_str());
    return true;
  }
  if (dstExists) Storage.rename(oldPath.c_str(), dstPath.c_str());
  return false;
}

// Ends a PUT whose body is in <path>.davtmp: the temp replaces `path` when
// every write landed (`ok`), else it is removed and the old file stays.
bool commitPut(HalFile& file, const String& path, const bool existed, bool ok) {
  const String tempPath = path + ".davtmp";
  // A write the card never committed must not replace the old file.
  ok = file.sync() && ok;
  ok = file.close() && ok;
  if (ok) {
    sdFontSystem.markRegistryDirtyForPath(path.c_str());
    ok = replaceFile(tempPath, path, existed);
  }
  if (!ok) {
    LOG_ERR("DAV", "Failed to finish PUT: %s", path.c_str());
    Storage.remove(tempPath.c_str());
    return false;
  }
  clearBookCachePreservingUserState(path.c_str());
  ImageFolderIndex::invalidateForPath(path.c_str());
  sdFontSystem.markRegistryDirtyForPath(path.c_str());
  return true;
}

#ifndef SIMULATOR
// PUT bodies handed to the serving task's loop (pumpPutStreams), so a long
// upload no longer holds every other request until it ends. Serving task only.
struct PutStream {
  NetworkClient client;  // fd() < 0: free slot
  HalFile file;          // <path>.davtmp
  String path;
  bool existed = false;
  bool ok = true;  // false after a short write: the rest of the body is read and dropped
  size_t remaining = 0;
  std::unique_ptr<uint8_t[]> buf;
  unsigned long lastRecvMs = 0;
};
constexpr int PUT_STREAMS = 2;  // a third concurrent PUT is read inline (blocking), as before
constexpr size_t PUT_CHUNK = 4096;
constexpr int PUT_CHUNKS_PER_PASS = 4;         // bounds one pass, so requests between passes stay quick
constexpr unsigned long PUT_STALL_MS = 30000;  // a client that sends nothing this long is dropped
PutStream putStreams[PUT_STREAMS];

bool putStreamHolds(const String& path) {
  return std::any_of(std::begin(putStreams), std::end(putStreams),
                     [&path](const PutStream& s) { return s.client.fd() >= 0 && s.path == path; });
}

// Takes over the client and the open temp file. False: no free slot or no
// buffer, and the caller reads the body inline.
bool startPutStream(WebServer& server, HalFile& file, const String& path, const bool existed) {
  for (PutStream& s : putStreams) {
    if (s.client.fd() >= 0) continue;
    s.buf = makeUniqueNoThrow<uint8_t[]>(PUT_CHUNK);  // PSRAM on device (above the 512 B internal limit)
    if (!s.buf) {
      LOG_ERR("DAV", "PUT stream: no %u-byte buffer, reading inline", static_cast<unsigned>(PUT_CHUNK));
      return false;
    }
    s.remaining = static_cast<size_t>(server.clientContentLength());
    // Only CrossPointWebServer registers this handler, on its PendingAwareWebServer.
    s.client = static_cast<PendingAwareWebServer&>(server).takeRawBody();
    s.file = std::move(file);
    s.path = path;
    s.existed = existed;
    s.ok = true;
    s.lastRecvMs = millis();
    LOG_DBG("DAV", "PUT fd %d streaming %u bytes to %s", s.client.fd(), static_cast<unsigned>(s.remaining),
            path.c_str());
    return true;
  }
  return false;
}

void releasePutStream(PutStream& s) {
  s.client.stop();
  s.buf.reset();
  s.path = String();
}

// Client gone, stalled or server stopping: no reply, the old file stays.
void abortPutStream(PutStream& s, const char* why) {
  LOG_INF("DAV", "PUT %s aborted: %s, %u bytes unread", s.path.c_str(), why, static_cast<unsigned>(s.remaining));
  s.file.close();
  Storage.remove((s.path + ".davtmp").c_str());
  releasePutStream(s);
}

void answerPutStream(PutStream& s, const int status) {
  const int fd = s.client.fd();
  const char* line = status == 500 ? "500 Internal Server Error" : status == 204 ? "204 No Content" : "201 Created";
  // handlePut's texts; 204 has no body and no Content-Length.
  const char* body = status == 500 ? "Write failed - incomplete upload or disk full" : "";
  char reply[192];
  const int len = status == 204
                      ? snprintf(reply, sizeof(reply), "HTTP/1.1 %s\r\nConnection: close\r\n\r\n", line)
                      : snprintf(reply, sizeof(reply),
                                 "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %u\r\nConnection: "
                                 "close\r\n\r\n%s",
                                 line, static_cast<unsigned>(strlen(body)), body);
  // A few bytes into a send buffer this connection has not used yet.
  if (lwip_send(fd, reply, static_cast<size_t>(len), MSG_DONTWAIT) != len) {
    LOG_ERR("DAV", "PUT fd %d: reply %d not sent", fd, status);
  }
  // Read what the client sent past the body: closing over unread bytes sends a TCP reset.
  while (lwip_recv(fd, s.buf.get(), PUT_CHUNK, MSG_DONTWAIT) > 0) {
  }
  LOG_DBG("DAV", "PUT END (streamed): %s, status %d", s.path.c_str(), status);
  releasePutStream(s);
}
#endif

// The Arduino parser reads a request body only for POST, PUT, PATCH and
// DELETE. Closed with the body (e.g. a PROPFIND's XML) still unread, lwIP
// answers with RST and drops any reply bytes not yet acked, so on a weak link
// the client can lose the reply; gvfs then waits forever (no request timeout).
// Lingering close: send FIN, read until the client closes, then let
// WebServer close the socket.
constexpr unsigned long LINGER_MS = 500;

void lingerClose(WebServer& s) {
#ifndef SIMULATOR
  if (s.header("Content-Length").toInt() <= 0) return;
  const int fd = s.client().fd();
  if (fd < 0 || lwip_shutdown(fd, SHUT_WR) != 0) return;
  const unsigned long startMs = millis();
  uint8_t sink[64];
  for (unsigned long waited = 0; waited < LINGER_MS; waited = millis() - startMs) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    const unsigned long left = LINGER_MS - waited;
    timeval timeout = {0, static_cast<suseconds_t>(left * 1000)};
    if (lwip_select(fd + 1, &fds, nullptr, nullptr, &timeout) <= 0) break;
    if (lwip_recv(fd, sink, sizeof(sink), MSG_DONTWAIT) <= 0) return;  // client closed (or reset)
  }
  LOG_DBG("DAV", "Linger: client still open after %lu ms", millis() - startMs);
#else
  (void)s;
#endif
}

constexpr const char* HIDDEN_ITEMS[] = {"System Volume Information", "XTCache"};
constexpr size_t HIDDEN_ITEM_COUNT = sizeof(HIDDEN_ITEMS) / sizeof(HIDDEN_ITEMS[0]);

// SdFat ignores leading spaces and trailing dots/spaces, and compares ASCII
// case-insensitively. Use views so checks do not allocate per directory entry.
std::string_view fatName(std::string_view name) {
  while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
  while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.remove_suffix(1);
  return name;
}

bool sameFatName(const std::string_view name, const std::string_view expected) {
  return name.size() == expected.size() && strncasecmp(name.data(), expected.data(), name.size()) == 0;
}

bool isProtectedPathSegment(std::string_view name) {
  name = fatName(name);
  return name.empty() || (!SETTINGS.showHiddenFiles && name.front() == '.') ||
         std::any_of(HIDDEN_ITEMS, HIDDEN_ITEMS + HIDDEN_ITEM_COUNT,
                     [name](const char* item) { return sameFatName(name, item); });
}

// RFC 1123 date format helper: "Sun, 06 Nov 1994 08:49:37 GMT"
// ESP32 doesn't have real-time clock set by default, so we use a fixed epoch date
// as a fallback. The date is not critical for WebDAV Class 1 operations.
const char* FIXED_DATE = "Thu, 01 Jan 2024 00:00:00 GMT";

// Formats a packed FAT timestamp (date << 16 | time, local wall-clock time) as
// an RFC 1123 GMT date. Falls back to FIXED_DATE when the entry has no usable time.
String httpDate(const uint32_t fatDateTime) {
  const uint16_t fatDate = static_cast<uint16_t>(fatDateTime >> 16);
  const uint16_t fatTime = static_cast<uint16_t>(fatDateTime);
  uint16_t year = static_cast<uint16_t>(1980 + (fatDate >> 9));
  uint8_t month = static_cast<uint8_t>((fatDate >> 5) & 15);
  uint8_t day = static_cast<uint8_t>(fatDate & 31);
  uint8_t hour = static_cast<uint8_t>(fatTime >> 11);
  uint8_t minute = static_cast<uint8_t>((fatTime >> 5) & 63);
  const uint8_t second = static_cast<uint8_t>((fatTime & 31) * 2);
  if (fatDateTime == 0 || !DaylightSaving::isValidDate(year, month, day) || hour > 23 || minute > 59 || second > 59) {
    return FIXED_DATE;
  }
  DaylightSaving::localToUtc(SETTINGS.clockUtcOffsetQ, SETTINGS.clockDstRule, year, month, day, hour, minute);

  static constexpr char kDays[][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static constexpr char kMonths[][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  char buf[32];
  snprintf(buf, sizeof(buf), "%s, %02u %s %04u %02u:%02u:%02u GMT", kDays[DaylightSaving::weekday(year, month, day)],
           static_cast<unsigned>(day), kMonths[month - 1], static_cast<unsigned>(year), static_cast<unsigned>(hour),
           static_cast<unsigned>(minute), static_cast<unsigned>(second));
  return String(buf);
}
}  // namespace

#ifndef SIMULATOR
bool pumpPutStreams() {
  bool progressed = false;
  for (PutStream& s : putStreams) {
    const int fd = s.client.fd();
    if (fd < 0) continue;
    for (int i = 0; i < PUT_CHUNKS_PER_PASS && s.remaining > 0; i++) {
      const int got = s.client.read(s.buf.get(), std::min(s.remaining, PUT_CHUNK));
      if (got <= 0) {
        // read() returns 0 both for "nothing yet" and at EOF; a peek tells them apart.
        uint8_t probe;
        if (got < 0 || lwip_recv(fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
          abortPutStream(s, "client gone");
        } else if (millis() - s.lastRecvMs > PUT_STALL_MS) {
          abortPutStream(s, "client stalled");
        }
        break;
      }
      s.remaining -= static_cast<size_t>(got);
      s.lastRecvMs = millis();
      progressed = true;
      if (s.ok && s.file.write(s.buf.get(), static_cast<size_t>(got)) != static_cast<size_t>(got)) {
        LOG_ERR("DAV", "PUT %s: SD write failed, dropping the rest of the body", s.path.c_str());
        s.ok = false;
      }
    }
    if (s.client.fd() >= 0 && s.remaining == 0) {
      const bool ok = commitPut(s.file, s.path, s.existed, s.ok);
      answerPutStream(s, ok ? (s.existed ? 204 : 201) : 500);
    }
  }
  return progressed;
}

void closePutStreams() {
  for (PutStream& s : putStreams) {
    if (s.client.fd() >= 0) abortPutStream(s, "server stopped");
  }
}
#endif

// ── RequestHandler interface ─────────────────────────────────────────────────

bool WebDAVHandler::canHandle(WebServer& server, HTTPMethod method, const String& uri) {
  (void)server;
  (void)uri;
  switch (method) {
    case HTTP_OPTIONS:
    case HTTP_PROPFIND:
    case HTTP_GET:
    case HTTP_HEAD:
    case HTTP_PUT:
    case HTTP_DELETE:
    case HTTP_MKCOL:
    case HTTP_MOVE:
    case HTTP_COPY:
    case HTTP_LOCK:
    case HTTP_UNLOCK:
      return true;
    default:
      return false;
  }
}

bool WebDAVHandler::canRaw(WebServer& server, const String& uri) {
  (void)uri;
  return server.method() == HTTP_PUT;
}

void WebDAVHandler::raw(WebServer& server, const String& uri, HTTPRaw& raw) {
  (void)uri;
  if (raw.status == RAW_START) {
    // A previous request's temp must not stay open across an early return below.
    if (_putFile) _putFile.close();
    _putOk = false;
    _putPath = getRequestPath(server);
    _putStreamed = false;
    _putBusy = false;
    // Partial PUT is not supported; writing the range as the whole file would
    // truncate it (RFC 9110 14.5: reply 400).
    if (isProtectedPath(_putPath) || !server.header("Content-Range").isEmpty()) {
      _putOk = false;
      return;
    }

    // Ensure parent directory exists
    int lastSlash = _putPath.lastIndexOf('/');
    if (lastSlash > 0) {
      String parentPath = _putPath.substring(0, lastSlash);
      if (!Storage.exists(parentPath.c_str())) {
        _putOk = false;
        return;
      }
    }

#ifndef SIMULATOR
    // Its temp file is open on the serving task's loop.
    if (putStreamHolds(_putPath)) {
      _putBusy = true;
      _putOk = false;
      return;
    }
#endif
    _putExisted = Storage.exists(_putPath.c_str());

    if (_putExisted) {
      HalFile existing = Storage.open(_putPath.c_str());
      if (existing && existing.isDirectory()) {
        existing.close();
        _putOk = false;
        return;
      }
      if (existing) existing.close();
    }

    // Write to a temp file to avoid destroying the original on failed upload
    String tempPath = _putPath + ".davtmp";
    Storage.remove(tempPath.c_str());
    _putOk = Storage.openFileForWrite("DAV", tempPath, _putFile);
    LOG_DBG("DAV", "PUT START: %s", _putPath.c_str());
#ifndef SIMULATOR
    _putStreamed =
        _putOk && server.clientContentLength() > 0 && startPutStream(server, _putFile, _putPath, _putExisted);
#endif

  } else if (raw.status == RAW_WRITE) {
    if (_stopping->load(std::memory_order_acquire)) {
      // The next read sees no client and ends the body with RAW_ABORTED.
      if (_putOk) LOG_INF("DAV", "PUT aborted by server stop after %u bytes", raw.totalSize);
      _putOk = false;
      server.client().stop();
      return;
    }
    if (_putFile && _putOk) {
      size_t written = _putFile.write(raw.buf, raw.currentSize);
      if (written != raw.currentSize) {
        _putOk = false;
      }
    }

  } else if (raw.status == RAW_END) {
    if (_putStreamed) return;
    // Also drops the temp of a body write that failed midway.
    if (_putFile) _putOk = commitPut(_putFile, _putPath, _putExisted, _putOk);
    LOG_DBG("DAV", "PUT END: %u bytes, ok=%d", raw.totalSize, _putOk);

  } else if (raw.status == RAW_ABORTED) {
    if (_putFile) _putFile.close();
    String tempPath = _putPath + ".davtmp";
    // A rejected PUT made no temp, and its <path>.davtmp may be a protected store's sibling.
    if (!isProtectedPath(_putPath)) Storage.remove(tempPath.c_str());
    _putOk = false;
  }
}

bool WebDAVHandler::handle(WebServer& server, HTTPMethod method, const String& uri) {
  (void)uri;
  switch (method) {
    case HTTP_OPTIONS:
      handleOptions(server);
      break;
    case HTTP_PROPFIND:
      handlePropfind(server);
      break;
    case HTTP_GET:
      handleGet(server);
      break;
    case HTTP_HEAD:
      handleHead(server);
      break;
    case HTTP_PUT:
      handlePut(server);
      break;
    case HTTP_DELETE:
      handleDelete(server);
      break;
    case HTTP_MKCOL:
      handleMkcol(server);
      break;
    case HTTP_MOVE:
      handleMove(server);
      break;
    case HTTP_COPY:
      handleCopy(server);
      break;
    case HTTP_LOCK:
      handleLock(server);
      break;
    case HTTP_UNLOCK:
      handleUnlock(server);
      break;
    default:
      return false;
  }
  if (method != HTTP_PUT && method != HTTP_DELETE) lingerClose(server);
  return true;
}

// ── OPTIONS ──────────────────────────────────────────────────────────────────

void WebDAVHandler::handleOptions(WebServer& s) {
  s.sendHeader("DAV", "1");
  s.sendHeader("Allow",
               "OPTIONS, GET, HEAD, PUT, DELETE, "
               "PROPFIND, MKCOL, MOVE, COPY, LOCK, UNLOCK");
  s.sendHeader("MS-Author-Via", "DAV");
  s.send(200);
  LOG_DBG("DAV", "OPTIONS %s", s.uri().c_str());
}

// ── PROPFIND ─────────────────────────────────────────────────────────────────

void WebDAVHandler::handlePropfind(WebServer& s) {
  String path = getRequestPath(s);
  int depth = getDepth(s);

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }
  LOG_DBG("DAV", "PROPFIND %s depth=%d", path.c_str(), depth);

  // Check if path exists
  if (!Storage.exists(path.c_str()) && path != "/") {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  HalFile root = Storage.open(path.c_str());
  if (!root) {
    if (path == "/") {
      // Root should always work — send minimal response
      s.setContentLength(CONTENT_LENGTH_UNKNOWN);
      s.send(207, "application/xml; charset=\"utf-8\"", "");
      s.sendContent(
          "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
          "<D:multistatus xmlns:D=\"DAV:\">\n");
      sendPropEntry(s, "/", true, 0, FIXED_DATE);
      s.sendContent("</D:multistatus>\n");
      s.sendContent("");
      return;
    }
    s.send(500, "text/plain", "Failed to open");
    return;
  }

  bool isDir = root.isDirectory();

  if (isDir && depth > 0) {
    root.close();
    if (!FsHelpers::directoryCanBeEnumerated(path.c_str())) {
      s.send(500, "text/plain", "Directory listing failed");
      return;
    }
    root = Storage.open(path.c_str());
    if (!root) {
      s.send(500, "text/plain", "Failed to reopen directory");
      return;
    }
  }

  s.setContentLength(CONTENT_LENGTH_UNKNOWN);
  s.send(207, "application/xml; charset=\"utf-8\"", "");
  s.sendContent(
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<D:multistatus xmlns:D=\"DAV:\">\n");

  // Entry for the resource itself
  if (isDir) {
    sendPropEntry(s, path, true, 0, FIXED_DATE);
  } else {
    sendPropEntry(s, path, false, root.size(), httpDate(root.modificationTime()));
    root.close();
    s.sendContent("</D:multistatus>\n");
    s.sendContent("");
    return;
  }

  // If depth > 0 and it's a directory, list children
  if (depth > 0) {
    HalFile file = root.openNextFile();
    char name[500];
    while (file) {
      file.getName(name, sizeof(name));

      if (!isProtectedPathSegment(name)) {
        String childPath = path;
        if (!childPath.endsWith("/")) childPath += "/";
        childPath += name;

        if (file.isDirectory()) {
          sendPropEntry(s, childPath, true, 0, FIXED_DATE);
        } else {
          sendPropEntry(s, childPath, false, file.size(), httpDate(file.modificationTime()));
        }
      }

      file.close();
      yield();
      file = root.openNextFile();
    }
    if (FsHelpers::directoryIterationFailed(root)) {
      LOG_ERR("DAV", "Directory listing failed before EOF: %s", path.c_str());
      root.close();
      s.client().stop();
      return;
    }
  }

  root.close();
  s.sendContent("</D:multistatus>\n");
  s.sendContent("");
}

void WebDAVHandler::sendPropEntry(WebServer& s, const String& path, bool isDir, size_t size,
                                  const String& lastModified) const {
  if (protectedpaths::isSensitivePath(path.c_str())) return;
  String href;
  urlEncodePath(path, href);
  // Ensure directory hrefs end with /
  if (isDir && !href.endsWith("/")) href += "/";

  String xml = "<D:response><D:href>";
  xml += href;
  xml += "</D:href><D:propstat><D:prop>";

  if (isDir) {
    xml += "<D:resourcetype><D:collection/></D:resourcetype>";
  } else {
    xml += "<D:resourcetype/>";
    xml += "<D:getcontentlength>";
    xml += String(size);
    xml += "</D:getcontentlength>";
    String mime = getMimeType(path);
    xml += "<D:getcontenttype>";
    xml += mime;
    xml += "</D:getcontenttype>";
  }

  xml += "<D:getlastmodified>";
  xml += lastModified;
  xml += "</D:getlastmodified>";

  xml += "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>\n";

  s.sendContent(xml);
}

// ── GET ──────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleGet(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "GET %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    // For directories, return a PROPFIND-like response or redirect
    s.send(405, "text/plain", "Method Not Allowed");
    return;
  }

  sendFileWithRange(s, file, getMimeType(path).c_str());
  file.close();
}

// ── HEAD ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleHead(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "HEAD %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "");
    return;
  }

  if (file.isDirectory()) {
    file.close();
    s.send(200, "text/html", "");
    return;
  }

  String contentType = getMimeType(path);
  s.sendHeader("Accept-Ranges", "bytes");
  s.setContentLength(file.size());
  s.send(200, contentType.c_str(), "");
  file.close();
}

// ── PUT ──────────────────────────────────────────────────────────────────────

void WebDAVHandler::handlePut(WebServer& s) {
  if (_putStreamed) return;  // pumpPutStreams() answers once the body is in
  // Body was already received via canRaw/raw callbacks
  String path = getRequestPath(s);
  LOG_DBG("DAV", "PUT %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (!s.header("Content-Range").isEmpty()) {
    s.send(400, "text/plain", "Partial PUT not supported");
    return;
  }

  if (_putBusy) {
    s.send(423, "text/plain", "Locked: upload to this path in progress");
    return;
  }

  if (!_putOk) {
    String tempPath = path + ".davtmp";
    Storage.remove(tempPath.c_str());
    s.send(500, "text/plain", "Write failed - incomplete upload or disk full");
    return;
  }

  s.send(_putExisted ? 204 : 201);
}

// ── DELETE ───────────────────────────────────────────────────────────────────

void WebDAVHandler::handleDelete(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "DELETE %s", path.c_str());

  if (path == "/" || path.isEmpty()) {
    s.send(403, "text/plain", "Cannot delete root");
    return;
  }

  if (isProtectedPath(path) || protectedpaths::isSensitivePath(path.c_str(), true)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "Failed to open");
    return;
  }

  if (file.isDirectory()) {
    // Check if directory is empty
    HalFile entry = file.openNextFile();
    if (entry) {
      entry.close();
      file.close();
      s.send(409, "text/plain", "Directory not empty");
      return;
    }
    file.close();
    if (Storage.rmdir(path.c_str())) {
      ImageFolderIndex::invalidateForPath(path.c_str());
      sdFontSystem.markRegistryDirtyForPath(path.c_str());
      s.send(204);
    } else {
      s.send(500, "text/plain", "Failed to remove directory");
    }
  } else {
    file.close();
    clearBookCache(path.c_str());
    if (Storage.remove(path.c_str())) {
      ImageFolderIndex::invalidateForPath(path.c_str());
      sdFontSystem.markRegistryDirtyForPath(path.c_str());
      s.send(204);
    } else {
      s.send(500, "text/plain", "Failed to delete file");
    }
  }
}

// ── MKCOL ────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleMkcol(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "MKCOL %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  // MKCOL must not have a body (RFC 4918)
  if (s.clientContentLength() > 0) {
    s.send(415, "text/plain", "Unsupported Media Type");
    return;
  }

  if (Storage.exists(path.c_str())) {
    s.send(405, "text/plain", "Already exists");
    return;
  }

  // Check parent exists
  int lastSlash = path.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = path.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      s.send(409, "text/plain", "Parent directory does not exist");
      return;
    }
  }

  if (Storage.mkdir(path.c_str())) {
    const String parentPath = lastSlash > 0 ? path.substring(0, lastSlash) : "/";
    const auto visibility = FsHelpers::directoryEntryVisibility(parentPath.c_str(), path.c_str());
    if (visibility != FsHelpers::DirectoryEntryVisibility::Visible) {
      const bool rolledBack = visibility == FsHelpers::DirectoryEntryVisibility::Missing && Storage.rmdir(path.c_str());
      LOG_ERR("DAV", "Created collection is not enumerable: %s (visibility=%u rollback=%d)", path.c_str(),
              static_cast<unsigned>(visibility), rolledBack);
      s.send(500, "text/plain", "Directory could not be added to its parent listing");
      return;
    }
    ImageFolderIndex::invalidateForPath(path.c_str());
    sdFontSystem.markRegistryDirtyForPath(path.c_str());
    s.send(201);
  } else {
    s.send(500, "text/plain", "Failed to create directory");
  }
}

// ── MOVE ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleMove(WebServer& s) {
  String srcPath = getRequestPath(s);
  String dstPath = getDestinationPath(s);
  bool overwrite = getOverwrite(s);

  LOG_DBG("DAV", "MOVE %s -> %s (overwrite=%d)", srcPath.c_str(), dstPath.c_str(), overwrite);

  if (srcPath == "/" || srcPath.isEmpty()) {
    s.send(403, "text/plain", "Cannot move root");
    return;
  }

  if (isProtectedPath(srcPath) || isProtectedPath(dstPath) || SerialRemote::isTokenPath(srcPath.c_str(), true) ||
      SerialRemote::isTokenPath(dstPath.c_str(), true) || protectedpaths::isSensitivePath(srcPath.c_str(), true) ||
      protectedpaths::isSensitivePath(dstPath.c_str(), true)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (dstPath.isEmpty()) {
    s.send(400, "text/plain", "Missing Destination header");
    return;
  }

  if (srcPath == dstPath) {
    s.send(204);
    return;
  }

  if (!Storage.exists(srcPath.c_str())) {
    s.send(404, "text/plain", "Source not found");
    return;
  }

  // Check destination parent exists
  int lastSlash = dstPath.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = dstPath.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      s.send(409, "text/plain", "Destination parent does not exist");
      return;
    }
  }

  bool dstExists = Storage.exists(dstPath.c_str());
  if (dstExists && !overwrite) {
    s.send(412, "text/plain", "Destination exists and Overwrite is F");
    return;
  }

  sdFontSystem.markRegistryDirtyForPath(dstPath.c_str());
  if (dstExists && (bookkey::hasSidecar(srcPath.c_str()) || bookkey::hasSidecar(dstPath.c_str()))) {
    s.send(409, "text/plain", "Move a protected book to an unused filename");
    return;
  }
  clearBookCache(srcPath.c_str());
  const bool success =
      dstExists ? replaceFile(srcPath, dstPath, true) : bookkey::moveFile(srcPath.c_str(), dstPath.c_str());

  if (success) {
    ImageFolderIndex::invalidateForPath(srcPath.c_str());
    sdFontSystem.markRegistryDirtyForPath(srcPath.c_str());
    ImageFolderIndex::invalidateForPath(dstPath.c_str());
    sdFontSystem.markRegistryDirtyForPath(dstPath.c_str());
    s.send(dstExists ? 204 : 201);
  } else {
    s.send(500, "text/plain", "Move failed");
  }
}

// ── COPY ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleCopy(WebServer& s) {
  String srcPath = getRequestPath(s);
  String dstPath = getDestinationPath(s);
  bool overwrite = getOverwrite(s);

  LOG_DBG("DAV", "COPY %s -> %s (overwrite=%d)", srcPath.c_str(), dstPath.c_str(), overwrite);

  if (isProtectedPath(srcPath) || isProtectedPath(dstPath) || SerialRemote::isTokenPath(srcPath.c_str(), true) ||
      SerialRemote::isTokenPath(dstPath.c_str(), true) || protectedpaths::isSensitivePath(srcPath.c_str(), true) ||
      protectedpaths::isSensitivePath(dstPath.c_str(), true)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (dstPath.isEmpty()) {
    s.send(400, "text/plain", "Missing Destination header");
    return;
  }

  if (srcPath == dstPath) {
    s.send(204);
    return;
  }

  if (!Storage.exists(srcPath.c_str())) {
    s.send(404, "text/plain", "Source not found");
    return;
  }

  HalFile srcFile = Storage.open(srcPath.c_str());
  if (!srcFile) {
    s.send(500, "text/plain", "Failed to open source");
    return;
  }

  if (srcFile.isDirectory()) {
    srcFile.close();
    s.send(403, "text/plain", "Cannot copy directories");
    return;
  }

  // Check destination parent exists
  int lastSlash = dstPath.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = dstPath.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      srcFile.close();
      s.send(409, "text/plain", "Destination parent does not exist");
      return;
    }
  }

  bool dstExists = Storage.exists(dstPath.c_str());
  if (dstExists && !overwrite) {
    srcFile.close();
    s.send(412, "text/plain", "Destination exists and Overwrite is F");
    return;
  }

  sdFontSystem.markRegistryDirtyForPath(dstPath.c_str());
  if (dstExists) {
    Storage.remove(dstPath.c_str());
  }

  HalFile dstFile;
  if (!Storage.openFileForWrite("DAV", dstPath, dstFile)) {
    srcFile.close();
    s.send(500, "text/plain", "Failed to create destination");
    return;
  }

  constexpr size_t COPY_BUFFER_SIZE = 4096;
  auto buf = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[COPY_BUFFER_SIZE]);
  if (!buf) {
    srcFile.close();
    dstFile.close();
    Storage.remove(dstPath.c_str());
    s.send(500, "text/plain", "Copy failed - out of memory");
    return;
  }

  bool copyOk = true;
  while (srcFile.available()) {
    int bytesRead = srcFile.read(buf.get(), COPY_BUFFER_SIZE);
    if (bytesRead <= 0) {
      copyOk = bytesRead == 0;
      if (!copyOk) LOG_ERR("DAV", "Source read failed during COPY");
      break;
    }
    size_t written = dstFile.write(buf.get(), bytesRead);
    if (written != (size_t)bytesRead) {
      copyOk = false;
      break;
    }
  }

  srcFile.close();
  dstFile.close();

  if (copyOk) {
    ImageFolderIndex::invalidateForPath(dstPath.c_str());
    sdFontSystem.markRegistryDirtyForPath(dstPath.c_str());
    s.send(dstExists ? 204 : 201);
  } else {
    Storage.remove(dstPath.c_str());
    s.send(500, "text/plain", "Copy failed - disk full?");
  }
}

// ── LOCK / UNLOCK (dummy for client compatibility) ───────────────────────────

void WebDAVHandler::handleLock(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "LOCK %s (dummy)", path.c_str());

  // Return a dummy lock token for client compatibility
  String xml =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<D:prop xmlns:D=\"DAV:\">\n"
      "<D:lockdiscovery><D:activelock>\n"
      "<D:locktype><D:write/></D:locktype>\n"
      "<D:lockscope><D:exclusive/></D:lockscope>\n"
      "<D:depth>infinity</D:depth>\n"
      "<D:owner><D:href>crosspoint</D:href></D:owner>\n"
      "<D:timeout>Second-3600</D:timeout>\n"
      "<D:locktoken><D:href>urn:uuid:dummy-lock-token</D:href></D:locktoken>\n"
      "<D:lockroot><D:href>/</D:href></D:lockroot>\n"
      "</D:activelock></D:lockdiscovery>\n"
      "</D:prop>\n";

  s.sendHeader("Lock-Token", "<urn:uuid:dummy-lock-token>");
  s.send(200, "application/xml; charset=\"utf-8\"", xml);
}

void WebDAVHandler::handleUnlock(WebServer& s) {
  LOG_DBG("DAV", "UNLOCK %s (dummy)", s.uri().c_str());
  s.send(204);
}

// ── Utility functions ────────────────────────────────────────────────────────

String WebDAVHandler::getRequestPath(WebServer& s) const {
  String uri = s.uri();
  String decoded = WebServer::urlDecode(uri);

  // Normalize using FsHelpers
  std::string normalized = FsHelpers::normalisePath(decoded.c_str());
  String result = normalized.c_str();

  if (result.isEmpty()) return "/";
  if (!result.startsWith("/")) result = "/" + result;

  // Remove trailing slash unless root
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }

  return result;
}

String WebDAVHandler::getDestinationPath(WebServer& s) const {
  String dest = s.header("Destination");
  if (dest.isEmpty()) return "";

  // Extract path from full URL: http://host/path -> /path
  // Find the third slash (after http://)
  int schemeEnd = dest.indexOf("://");
  if (schemeEnd >= 0) {
    int pathStart = dest.indexOf('/', schemeEnd + 3);
    if (pathStart >= 0) {
      dest = dest.substring(pathStart);
    } else {
      dest = "/";
    }
  }

  String decoded = WebServer::urlDecode(dest);
  std::string normalized = FsHelpers::normalisePath(decoded.c_str());
  String result = normalized.c_str();

  if (result.isEmpty()) return "/";
  if (!result.startsWith("/")) result = "/" + result;

  // Remove trailing slash unless root
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }

  return result;
}

void WebDAVHandler::urlEncodePath(const String& path, String& out) const {
  out = "";
  for (unsigned int i = 0; i < path.length(); i++) {
    char c = path.charAt(i);
    if (c == '/') {
      out += '/';
    } else if (c == ' ') {
      out += "%20";
    } else if (c == '%') {
      out += "%25";
    } else if (c == '#') {
      out += "%23";
    } else if (c == '?') {
      out += "%3F";
    } else if (c == '&') {
      out += "%26";
    } else if ((uint8_t)c > 127) {
      // Encode non-ASCII bytes
      char hex[4];
      snprintf(hex, sizeof(hex), "%%%02X", (uint8_t)c);
      out += hex;
    } else {
      out += c;
    }
  }
}

bool WebDAVHandler::isProtectedPath(const String& path) const {
  if (SerialRemote::isTokenPath(path.c_str()) || protectedpaths::isSensitivePath(path.c_str())) return true;
  // Check every segment of the path, not just the last one.
  // This prevents access to e.g. /.hidden/somefile or /System Volume Information/foo
  int start = 0;
  while (start < (int)path.length()) {
    if (path.charAt(start) == '/') {
      start++;
      continue;
    }
    int end = path.indexOf('/', start);
    if (end == -1) end = path.length();

    const std::string_view segment(path.c_str() + start, end - start);
    if (isProtectedPathSegment(segment)) return true;

    start = end + 1;
  }

  return false;
}

int WebDAVHandler::getDepth(WebServer& s) const {
  String depth = s.header("Depth");
  if (depth == "0") return 0;
  if (depth == "1") return 1;
  // "infinity" or missing → treat as 1 (Class 1 servers don't need to support infinity)
  return 1;
}

bool WebDAVHandler::getOverwrite(WebServer& s) const {
  String ow = s.header("Overwrite");
  if (ow == "F" || ow == "f") return false;
  return true;  // Default is T
}

String WebDAVHandler::getMimeType(const String& path) {
  if (FsHelpers::hasEpubExtension(path)) return "application/epub+zip";
  if (FsHelpers::checkFileExtension(path, ".pdf")) return "application/pdf";
  if (FsHelpers::hasTxtExtension(path)) return "text/plain";
  if (FsHelpers::checkFileExtension(path, ".html") || FsHelpers::checkFileExtension(path, ".htm")) return "text/html";
  if (FsHelpers::checkFileExtension(path, ".css")) return "text/css";
  if (FsHelpers::checkFileExtension(path, ".js")) return "application/javascript";
  if (FsHelpers::checkFileExtension(path, ".json")) return "application/json";
  if (FsHelpers::checkFileExtension(path, ".xml")) return "application/xml";
  if (FsHelpers::hasJpgExtension(path)) return "image/jpeg";
  if (FsHelpers::hasPngExtension(path)) return "image/png";
  if (FsHelpers::hasGifExtension(path)) return "image/gif";
  if (FsHelpers::checkFileExtension(path, ".svg")) return "image/svg+xml";
  if (FsHelpers::checkFileExtension(path, ".zip")) return "application/zip";
  if (FsHelpers::checkFileExtension(path, ".gz")) return "application/gzip";
  return "application/octet-stream";
}
