#include <Arduino.h>
#include <LittleFS.h>
#include <Update.h>
#include <esp_task_wdt.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
// Web.h (hence WebServer.h) must come before the async headers: with
// WEBSERVER_H already defined, ESPAsyncWebServer enables its compatibility
// guard instead of redeclaring the HTTP_* method enum.
#include "Web.h"
#include "GitOTA.h"
#include "VersionParse.h"
#include "ConfigSettings.h"
#include "Utils.h"
#include "Somfy.h"
#include "MQTT.h"
#include "Rollback.h"
#include "SSDP.h"
#include "ConfigFile.h"
#include "Network.h"
#include "WebAsync.h"

extern ConfigSettings settings;
extern SomfyShadeController somfy;
extern Web webServer;
extern MQTTClass mqtt;
extern SSDPClass SSDP;
extern rebootDelay_t rebootDelay;
extern Network net;

// Upload gate. The async_tcp task interleaves the chunks of concurrent uploads
// freely, so a single flag reset by every first chunk let one connection write
// into, or switch off, another's flash. The request that passes the auth check
// at its first chunk now owns the upload until it ends; chunks and completion
// handlers of any other request are refused. All of it under SomfyGuard.
static AsyncWebServerRequest *g_uploadOwner = nullptr;
static bool g_asyncUploadAuth = false;  // the owner's upload is still healthy
static size_t g_asyncUploadBytes = 0;
static bool g_otaFlashing = false;      // Update.begin() succeeded, not yet ended or aborted
static bool g_otaIsFs = false;          // ...on the LittleFS partition
static uint32_t g_uploadActivity = 0;   // millis() of the owner's last chunk
static const char *g_uploadRefusal = nullptr; // why the owner's file was refused before any erase
static void otaFinish(bool ok);
// Takes the upload for `request`; false when another upload is in progress or
// the request may not upload.
static bool uploadClaim(AsyncWebServerRequest *request) {
  // The owner is released when its request ends (onDisconnect below). Should
  // that ever be missed, an owner silent for 30s with no flash open is taken
  // over rather than refusing every upload until a reboot.
  if(g_uploadOwner && g_uploadOwner != request &&
     (g_otaFlashing || (uint32_t)(millis() - g_uploadActivity) < 30000)) return false;
  if(!(webAsync.isSameOrigin(request) && webAsync.isAuthenticated(request, true))) return false;
  g_uploadOwner = request;
  g_uploadActivity = millis();
  g_asyncUploadAuth = true;
  g_asyncUploadBytes = 0;
  g_uploadRefusal = nullptr;
  webServer.uploadSuccess = false;
  // Runs however the request ends, answered or dropped. A flash still open at
  // that point was abandoned by the client mid-upload: roll it back now rather
  // than wait for the stall timeout.
  request->onDisconnect([request]() {
    SomfyGuard guard;
    if(g_uploadOwner != request) return;
    if(g_otaFlashing) {
      Update.abort();
      otaFinish(false);
      Serial.println("Upload dropped by the client - flash aborted");
    }
    g_uploadOwner = nullptr;
    g_asyncUploadAuth = false;
  });
  return true;
}
static bool uploadOwned(AsyncWebServerRequest *request) {
  if(request != g_uploadOwner || !g_asyncUploadAuth) return false;
  g_uploadActivity = millis();
  return true;
}
#define ASYNC_RESTORE_MAX_UPLOAD (128 * 1024)
#define ASYNC_SHADECFG_MAX_UPLOAD (64 * 1024)

// The sync server fills g_content from the loop task without taking the lock,
// so the async transport gets its own buffer for the dual-serving phase. The
// async_tcp task runs handlers one at a time: one buffer is enough. Sized to
// hold the largest single response (a full /controller) so it sends one-shot
// rather than falling back to the slow stream path.
// Sized for the largest single response: /bootstrap carries the controller
// payload plus the three settings blocks. Overflowing only costs speed (the
// formatter falls back to streaming), but that fallback is what this whole
// endpoint exists to avoid.
// Allocated by WebAsync::begin().
#define ASYNC_CONTENT_SIZE 12288
static char *g_asyncContent = nullptr;

void JsonAsyncResponse::begin(AsyncWebServerRequest *request, char *buff, size_t buffSize) {
  this->request = request;
  this->overflow = nullptr;
  this->buff = buff;
  this->buffSize = buffSize;
  this->_len = 0;
  this->buff[0] = '\0';
  this->_objects = 0;
  this->_arrays = 0;
  this->_nocomma = true;
}
void JsonAsyncResponse::_safecat(const char *val, bool escape) {
  size_t vlen = (escape ? this->calcEscapedLength(val) : strlen(val)) + (escape ? 2 : 0);
  if(this->_len + vlen >= this->buffSize) {
    // Staging buffer full: switch to (or continue) streaming the remainder.
    // Only reached by responses larger than the buffer - oversize configs.
    if(!this->overflow) this->overflow = this->request->beginResponseStream("application/json");
    if(this->_len) { this->overflow->write((const uint8_t *)this->buff, this->_len); this->_len = 0; this->buff[0] = '\0'; }
    if(vlen >= this->buffSize) {
      Serial.printf("JSON value exceeds response buffer %d - %d\n", this->buffSize, vlen);
      return;
    }
  }
  char *p = this->buff + this->_len;
  if(escape) {
    *p++ = '"';
    p += this->escapeString(val, p);
    *p++ = '"';
    *p = '\0';
    this->_len = (size_t)(p - this->buff);
  }
  else {
    strcpy(p, val);
    this->_len += vlen;
  }
}
void JsonAsyncResponse::finish(const char *contentType) {
  if(this->overflow) {
    if(this->_len) this->overflow->write((const uint8_t *)this->buff, this->_len);
    this->request->send(this->overflow);
    this->overflow = nullptr; // ownership handed to the request
  }
  else {
    // One-shot: the whole body goes to LWIP at once for an initial-window burst.
    this->request->send(200, contentType, this->buff);
  }
}
void JsonAsyncResponse::discard() {
  if(this->overflow) { delete this->overflow; this->overflow = nullptr; }
}
// Build a JSON body with `build` into the staging buffer under the somfy lock,
// then send it one-shot. The fast path shared by every GET read.
template<typename F>
static void asyncSendJson(AsyncWebServerRequest *request, F build) {
  JsonAsyncResponse resp;
  {
    SomfyGuard guard;
    resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
    build(resp);
  }
  resp.finish();
}

// Accumulates a JSON request body into request->_tempObject (freed by the
// request destructor), mirroring the sync server's arg("plain"). Bodies over
// the cap are dropped: the largest legitimate payload is the /restoreRfStats
// export (~8KB), everything else stays under 1KB.
static void asyncBufferBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
  // The sync server never exposes a body on GET; mirror that so a degenerate
  // GET-with-body behaves identically on both transports.
  if(request->method() == ASYNC_HTTP_GET) return;
  if(total == 0 || total > 16384) return;
  if(index == 0 && request->_tempObject == nullptr) request->_tempObject = malloc(total + 1);
  if(request->_tempObject != nullptr) {
    memcpy((uint8_t *)request->_tempObject + index, data, len);
    if(index + len == total) ((char *)request->_tempObject)[total] = '\0';
  }
}
static const char *asyncBody(AsyncWebServerRequest *request) {
  return (const char *)request->_tempObject;
}
// Same responses as Web::handleDeserializationError, for the async transport.
static void asyncDeserializationError(AsyncWebServerRequest *request, DeserializationError &err) {
  switch (err.code()) {
    case DeserializationError::InvalidInput:
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Invalid JSON payload\"}"));
      break;
    case DeserializationError::NoMemory:
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Out of memory parsing JSON\"}"));
      break;
    default:
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"General JSON Deserialization failed\"}"));
      break;
  }
}

// ---- WebRequest bound to an async request. --------------------------------
HTTPMethod WebAsyncRequest::method() {
  switch(this->_request->method()) {
    case ASYNC_HTTP_GET: return HTTP_GET;
    case ASYNC_HTTP_POST: return HTTP_POST;
    case ASYNC_HTTP_PUT: return HTTP_PUT;
    case ASYNC_HTTP_DELETE: return HTTP_DELETE;
    case ASYNC_HTTP_PATCH: return HTTP_PATCH;
    case ASYNC_HTTP_HEAD: return HTTP_HEAD;
    case ASYNC_HTTP_OPTIONS: return HTTP_OPTIONS;
    default: return HTTP_ANY;
  }
}
bool WebAsyncRequest::hasParam(const char *name) { return this->_request->hasParam(name); }
String WebAsyncRequest::param(const char *name) {
  const AsyncWebParameter *p = this->_request->getParam(name);
  return p ? p->value() : String();
}
bool WebAsyncRequest::hasBody() { return this->_request->_tempObject != nullptr; }
const char *WebAsyncRequest::body() {
  // Never nullptr: an absent body must behave like the sync server's empty
  // arg("plain") when fed to deserializeJson.
  return this->_request->_tempObject ? (const char *)this->_request->_tempObject : "";
}
void WebAsyncRequest::send(int code, const char *contentType, const char *content) {
  if(this->_sent) return;
  this->_resp.discard(); // drop any overflow stream begun before this error
  this->_sent = true;
  this->_request->send(code, contentType, content);
}
bool WebAsyncRequest::ensureAuth(bool cfg) {
  bool ok = webAsync.ensureAuth(this->_request, cfg);
  if(!ok) this->_sent = true;  // ensureAuth answered 403/401 itself
  return ok;
}
bool WebAsyncRequest::sameOrigin() { return webAsync.isSameOrigin(this->_request); }
IPAddress WebAsyncRequest::remoteIP() { return this->_request->client()->remoteIP(); }
JsonResponse &WebAsyncRequest::beginJson() {
  this->_resp.begin(this->_request, g_asyncContent, ASYNC_CONTENT_SIZE);
  return this->_resp;
}
void WebAsyncRequest::endJson() {
  if(this->_sent) { this->_resp.discard(); return; } // an error already went out first
  this->_sent = true;
  this->_resp.finish();
}
void WebAsyncRequest::finish() {
  if(this->_sent) return;
  this->_resp.discard();
  // The sync server closes without a response on these paths; do the same
  // rather than leaving the request open until the client gives up.
  this->_request->client()->close();
}

bool WebAsync::isAuthenticated(AsyncWebServerRequest *request, bool cfg) {
  if(settings.Security.type == security_types::None) return true;
  else if(!cfg && (settings.Security.permissions & static_cast<uint8_t>(security_permissions::ConfigOnly)) == 0x01) return true;
  else if(request->hasHeader(F("apikey"))) {
    char token[65];
    memset(token, 0x00, sizeof(token));
    webServer.createAPIToken(request->client()->remoteIP(), token);
    if(!Web::secureEquals(token, request->header(F("apikey")).c_str())) return false;
    return true;
  }
  return false;
}
bool WebAsync::isSameOrigin(AsyncWebServerRequest *request) {
  return webServer.originAllowed(request->host(), request->header(F("Origin")), request->header(F("Referer")), request->header(F("Sec-Fetch-Site")));
}
bool WebAsync::ensureAuth(AsyncWebServerRequest *request, bool cfg) {
  // Same order as the sync twin: same-origin first so the anti-rebinding check
  // also covers Security::None devices.
  if(!this->isSameOrigin(request)) {
    request->send(403, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Cross-origin or forbidden host\"}"));
    return false;
  }
  if(this->isAuthenticated(request, cfg)) return true;
  request->send(401, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Not authenticated\"}"));
  return false;
}

// Phase 1 of the async migration: the shared-state lock and the static
// assets, served in parallel from the async_tcp task. API routes follow in
// later phases; until the cutover the synchronous server owns port 80.

extern Web webServer;
extern GitUpdater git;

SemaphoreHandle_t g_somfyLock = nullptr;
WebAsync webAsync;
static AsyncWebServer asyncServer(WebAsync::PORT);

// Same CSP as the synchronous streamer: the page uses inline scripts and
// styles, the live WebSocket runs on :8080, release notes come from GitHub.
static const char _csp[] PROGMEM =
  "default-src 'self'; script-src 'self' 'unsafe-inline'; "
  "style-src 'self' 'unsafe-inline'; img-src 'self' data:; "
  "connect-src 'self' https://api.github.com ws://*:8080 wss://*:8080; "
  "object-src 'none'; base-uri 'self'; frame-ancestors 'none'";

// ---- Bounded file-transfer concurrency. ----------------------------------
// A browser cold load asks for every asset at once. Six large transfers in
// flight exhausted the board (heap plus the AsyncTCP event queue) and killed
// the whole network stack, so only a few run at a time and the rest wait
// their turn: the client simply sees a slower first byte instead of a dead
// device. The sync server has always effectively done this, one at a time.
#define ASYNC_MAX_FILE_XFER 3
// Sized above the number of connections LWIP can hold at once (16 PCBs), so
// a client that got a connection is always served: it waits its turn instead
// of being refused. The 503 below is therefore unreachable in practice and
// only exists so the array can never overflow.
#define ASYNC_MAX_PENDING 18
struct pending_file_t {
  AsyncWebServerRequest *request = nullptr;
  const char *path = nullptr;         // always a string literal or a static
  const char *contentType = nullptr;  // idem
  bool cache = false;
  bool index = false;                 // index.html also carries the CSP headers
};
static uint8_t g_activeXfer = 0;
static pending_file_t g_pending[ASYNC_MAX_PENDING];
static void startFileTransfer(AsyncWebServerRequest *request, const char *path, const char *contentType, bool cache, bool index);
// Runs when a served connection closes: frees the slot and starts the next
// queued transfer, if any. Called from the async_tcp task.
static void onFileTransferDone() {
  if(g_activeXfer) g_activeXfer--;
  for(uint8_t i = 0; i < ASYNC_MAX_PENDING; i++) {
    if(!g_pending[i].request) continue;
    pending_file_t p = g_pending[i];
    g_pending[i].request = nullptr;
    startFileTransfer(p.request, p.path, p.contentType, p.cache, p.index);
    return;
  }
}
static void startFileTransfer(AsyncWebServerRequest *request, const char *path, const char *contentType, bool cache, bool index) {
  File f = LittleFS.open(String(path) + ".gz", "r");
  if(!f) f = LittleFS.open(path, "r");
  if(!f) {
    request->send(index ? 500 : 404, "text/plain", index ? "Error opening file" : "404: Not Found");
    return;
  }
  g_activeXfer++;
  // The response is sent with Connection: close, so the disconnect marks the
  // end of this transfer.
  request->onDisconnect([]() { onFileTransferDone(); });
  AsyncWebServerResponse *response = request->beginResponse(f, String(path), String(contentType));
  // The file response adds this by itself; inline is the default behavior
  // anyway and the synchronous server never sent it. Dropped so the headers
  // stay identical to what the UI was served before the cutover.
  response->removeHeader("Content-Disposition", "inline");
  if(cache) response->addHeader(F("Cache-Control"), F("public, max-age=604800, immutable"));
  if(index) {
    // This document carries the content hashes of the bundles, so it is the
    // one file that must never be reused blind. With no directive at all a
    // proxy or a service worker may cache it heuristically, and stale HTML
    // pointing at fresh assets is what makes a page fight itself and reload.
    response->addHeader(F("Cache-Control"), F("no-cache, must-revalidate"));
    response->addHeader(F("Content-Security-Policy"), FPSTR(_csp));
    response->addHeader(F("X-Content-Type-Options"), F("nosniff"));
  }
  request->send(response);
}
// Serve now if a slot is free, otherwise hold the request until one frees.
static void serveFileGated(AsyncWebServerRequest *request, const char *path, const char *contentType, bool cache, bool index) {
  webServer.lastActivity = millis();
  if(git.lockFS) {
    request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Filesystem update in progress\"}"));
    return;
  }
  if(g_activeXfer < ASYNC_MAX_FILE_XFER) { startFileTransfer(request, path, contentType, cache, index); return; }
  for(uint8_t i = 0; i < ASYNC_MAX_PENDING; i++) {
    if(g_pending[i].request) continue;
    g_pending[i].request = request;
    g_pending[i].path = path;
    g_pending[i].contentType = contentType;
    g_pending[i].cache = cache;
    g_pending[i].index = index;
    // If the client gives up while queued, drop the slot: the request object
    // is destroyed right after this callback and must never be touched again.
    request->onDisconnect([i]() { g_pending[i].request = nullptr; });
    return;
  }
  request->send(503, "text/plain", "Server busy");
}
// Opens path.gz (or path) with a SINGLE LittleFS open and hands the already
// open File to the library's own file response.
//
// Do NOT be tempted to replace this with a hand-rolled responder that fills
// the whole TCP window on every ACK: it measures faster on one request but
// floods the AsyncTCP event queue (each write triggers acks which trigger
// more writes). Past ~4 concurrent transfers the queue congests, the library
// starts discarding poll events, connections stall and the whole LWIP stack
// stops accepting - on every port, sync included. It took a power cycle.
// The library's in-flight credit pacing exists precisely to prevent that.
//
// The win kept here is the open: exists()+open() scans the directory twice,
// which measured as a constant ~30ms per request whatever the file size.
static void serveFastFile(AsyncWebServerRequest *request, const char *path, const char *contentType, bool cache) {
  serveFileGated(request, path, contentType, cache, false);
}
static void serveIndex(AsyncWebServerRequest *request) {
  serveFileGated(request, "/index.html", "text/html", false, true);
}
// Captures SSDP.schema()'s raw-HTTP output into a String so the XML body can
// be split from its embedded header block.
class SchemaCapture : public Print {
  public:
    String out;
    size_t write(uint8_t c) override { this->out += (char)c; return 1; }
    size_t write(const uint8_t *buf, size_t len) override {
      for(size_t i = 0; i < len; i++) this->out += (char)buf[i];
      return len;
    }
};
// Closes the flash session; the Update itself is already ended or aborted. A
// filesystem flash always writes the shades back, into the new image or into
// a fresh filesystem when the image does not mount. A failed flash is not
// followed by a reboot, so the radio and MQTT go back to work here.
static void otaFinish(bool ok) {
  if(!g_otaFlashing) return;
  g_otaFlashing = false;
  if(g_otaIsFs) {
    git.lockFS = false;
    somfy.commitAfterFsFlash();
  }
  webAsync.otaInProgress = false;
  if(!ok) {
    somfy.transceiver.resumeTx(); // receive and the queued transmissions
    mqtt.begin();
  }
}
// Shared firmware/filesystem flash chunk handler. isApp selects the SPIFFS
// (LittleFS) partition and its commit()/no-rollback behavior; otherwise the
// application partition with an OTA-rollback pending marker. Mirrors the sync
// updateFirmware/updateApplication upload lambdas.
static void asyncOtaUpload(AsyncWebServerRequest *request, size_t index, uint8_t *data, size_t len, bool final, bool isApp) {
  esp_task_wdt_reset();
  // Flash writes run under the lock so a stall abort or a disconnect, which
  // also run under it, can never interleave with one.
  SomfyGuard guard;
  if(index == 0) {
    if(!uploadClaim(request)) return;
    // Everything that can be checked is checked before the first erase: a
    // refused file leaves the partition, and the device, untouched.
    const esp_partition_t *target = isApp
      ? esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL)
      : esp_ota_get_next_update_partition(NULL);
    const char *refusal = nullptr;
    if(Update.isRunning() || git.status == GIT_UPDATING) refusal = "another update is running";
    // The multipart body adds a few hundred bytes of framing around the file.
    else if(!target || request->contentLength() > target->size + 4096) refusal = "the file is larger than the partition";
    // A LittleFS image opens with its superblock: revision, tag, then "littlefs".
    else if(isApp && (len < 16 || memcmp(data + 8, "littlefs", 8) != 0)) refusal = "the file is not a LittleFS image";
    else if(!Update.begin(UPDATE_SIZE_UNKNOWN, isApp ? U_SPIFFS : U_FLASH)) {
      Update.printError(Serial);
      refusal = "the update could not start";
    }
    if(refusal) {
      Serial.printf("Upload refused: %s\n", refusal);
      g_uploadRefusal = refusal;
      g_asyncUploadAuth = false;
      return;
    }
    g_otaFlashing = true;
    g_otaIsFs = isApp;
    somfy.transceiver.end(); // no radio interrupts during the flash
    mqtt.end();
    // No file is read or written while the LittleFS partition is rewritten.
    if(isApp) git.lockFS = true;
    webAsync.otaInProgress = true; // loop() stops touching somfy until we finish
  }
  if(!uploadOwned(request) || !g_otaFlashing) return;
  webAsync.otaActivity = millis();
  if(len && Update.write(data, len) != len) {
    Update.printError(Serial);
    Update.abort();
    g_asyncUploadAuth = false;
    otaFinish(false);
    return;
  }
  if(final) {
    const bool ok = Update.end(true);
    if(ok) {
      webServer.uploadSuccess = true;
      if(!isApp) OTARollback::markPending(); // application partition flashed
    }
    else {
      Update.printError(Serial);
      g_asyncUploadAuth = false;
    }
    otaFinish(ok);
  }
}
// Completion of /updateFirmware and /updateApplication. Only the owner of the
// upload gets a verdict, and only a successful flash reboots: after a failure
// the device keeps running, so the page open in the browser can retry even
// when the web UI files were lost with the filesystem.
static void asyncOtaRespond(AsyncWebServerRequest *request, bool isApp) {
  SomfyGuard guard;
  if(request != g_uploadOwner) {
    request->send(409, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Another upload is in progress\"}"));
    return;
  }
  if(g_uploadRefusal) {
    // Refused before the first erase: nothing changed, the page can reload.
    char out[160];
    snprintf(out, sizeof(out), "{\"status\":\"ERROR\",\"desc\":\"Update refused: %s. Nothing was changed.\"}", g_uploadRefusal);
    request->send(400, "application/json", out);
    return;
  }
  if(!webServer.uploadSuccess) {
    if(isApp) request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Error updating application: the file system was not updated. Your shades are kept; retry the update before reloading this page.\"}"));
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Error updating firmware: the device keeps its current version.\"}"));
    return;
  }
  if(isApp) request->send(200, "application/json", F("{\"status\":\"SUCCESS\",\"desc\":\"Successfully updated application\"}"));
  else request->send(200, "application/json", F("{\"status\":\"SUCCESS\",\"desc\":\"Successfully updated firmware\"}"));
  rebootDelay.reboot = true;
  rebootDelay.rebootTime = millis() + 500;
}
// Shade-config upload -> /shades.tmp, then loaded/validated. Mirrors the sync
// updateShadeConfig upload lambda.
static void asyncShadeConfigUpload(AsyncWebServerRequest *request, size_t index, uint8_t *data, size_t len, bool final) {
  SomfyGuard guard;
  if(index == 0) {
    if(!uploadClaim(request)) return;
    if(git.lockFS) { g_asyncUploadAuth = false; return; } // filesystem being flashed
    File fup = LittleFS.open("/shades.tmp", "w");
    fup.close();
  }
  if(!uploadOwned(request)) return;
  if(len) {
    // The header of a shade config: three space-padded digits then ','.
    if(g_asyncUploadBytes == 0 && len > 0) {
      bool looksValid = len >= 4 && data[3] == ',';
      for(uint8_t i = 0; looksValid && i < 3; i++) {
        char c = (char)data[i];
        if(c != ' ' && (c < '0' || c > '9')) looksValid = false;
      }
      if(!looksValid) {
        g_asyncUploadAuth = false;
        Serial.println("Update aborted: not a shade configuration file");
        LittleFS.remove("/shades.tmp");
        return;
      }
    }
    g_asyncUploadBytes += len;
    if(g_asyncUploadBytes > ASYNC_SHADECFG_MAX_UPLOAD) {
      g_asyncUploadAuth = false;
      LittleFS.remove("/shades.tmp");
      return;
    }
    File fup = LittleFS.open("/shades.tmp", "a");
    if(!fup) { g_asyncUploadAuth = false; return; }
    if(fup.write(data, len) != len) g_asyncUploadAuth = false;
    fup.close();
  }
  if(final) {
    if(g_asyncUploadBytes == 0) { LittleFS.remove("/shades.tmp"); return; }
    // loadShadesFile() validates before touching the live arrays.
    if(!somfy.loadShadesFile("/shades.tmp"))
      Serial.println("Shade configuration upload rejected as invalid");
  }
}
// Backup-restore upload -> /shades.tmp, applied in the completion handler.
// Mirrors the sync /restore upload lambda.
static void asyncRestoreUpload(AsyncWebServerRequest *request, size_t index, uint8_t *data, size_t len, bool final) {
  esp_task_wdt_reset();
  SomfyGuard guard;
  if(index == 0) {
    if(!uploadClaim(request)) return;
    if(git.lockFS) { g_asyncUploadAuth = false; return; } // filesystem being flashed
    File fup = LittleFS.open("/shades.tmp", "w");
    fup.close();
  }
  if(!uploadOwned(request)) return;
  if(len) {
    g_asyncUploadBytes += len;
    if(g_asyncUploadBytes > ASYNC_RESTORE_MAX_UPLOAD) {
      g_asyncUploadAuth = false;
      return;
    }
    // A short write would restore a truncated backup: refuse the upload instead.
    File fup = LittleFS.open("/shades.tmp", "a");
    const bool written = fup && fup.write(data, len) == len;
    if(fup) fup.close();
    if(!written) { g_asyncUploadAuth = false; return; }
  }
  if(final) webServer.uploadSuccess = true;
}
void WebAsync::abortStalledOta() {
  SomfyGuard guard; // chunk writes hold it: never abort in the middle of one
  if(!this->otaInProgress || !g_otaFlashing) return;
  if((int32_t)(millis() - this->otaActivity) < 15000) return;
  // A flash that has not advanced for 15s is abandoned: drop it, write the
  // shades back if it was the filesystem, and put the radio and MQTT back to
  // work. The device stays reachable so the user can retry.
  Update.abort();
  g_asyncUploadAuth = false; // any late chunk of that upload is dropped
  otaFinish(false);
  Serial.println("Async OTA stalled - aborted, releasing somfy");
}
void WebAsync::begin() {
  if(!g_asyncContent) g_asyncContent = (char *)malloc(ASYNC_CONTENT_SIZE);
  if(!g_asyncContent) { Serial.println("No memory for the web response buffer"); ESP.restart(); }
  somfyLockInit();
  asyncServer.on("/", ASYNC_HTTP_GET, serveIndex);
  asyncServer.on("/index.html", ASYNC_HTTP_GET, serveIndex);
  // Explicit asset routes through the fast file responder, mirroring the sync
  // server's explicit list (a catch-all serveStatic also exposed files the
  // sync server never served, like /appversion).
  asyncServer.on("/index.js", ASYNC_HTTP_GET, [](AsyncWebServerRequest *r) { serveFastFile(r, "/index.js", "text/javascript", true); });
  asyncServer.on("/app.css", ASYNC_HTTP_GET, [](AsyncWebServerRequest *r) { serveFastFile(r, "/app.css", "text/css", true); });
  asyncServer.on("/favicon.svg", ASYNC_HTTP_GET, [](AsyncWebServerRequest *r) { serveFastFile(r, "/favicon.svg", "image/svg+xml", true); });
  asyncServer.on("/editionWifi.webp", ASYNC_HTTP_GET, [](AsyncWebServerRequest *r) { serveFastFile(r, "/editionWifi.webp", "image/webp", true); });
  asyncServer.on("/editionEthernet.webp", ASYNC_HTTP_GET, [](AsyncWebServerRequest *r) { serveFastFile(r, "/editionEthernet.webp", "image/webp", true); });
  // ---- Phase 2 pilot GET routes: shared emitters, per-transport shells. ----
  asyncServer.on("/loginContext", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    // Deliberately unauthenticated, like the sync twin: it feeds the login page.
    webServer.lastActivity = millis();
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitLoginContext(resp); });
  });
  asyncServer.on("/rfStats", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, true)) return;
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitRfStats(resp); });
  });
  asyncServer.on("/shades", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    bool secrets = webAsync.isAuthenticated(request, true);
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      resp.beginArray();
      somfy.toJSONShades(resp, secrets);
      resp.endArray();
    });
  });
  // Settings family: same auth gates as the sync twins.
  asyncServer.on("/modulesettings", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    // Public on the sync server too: general module info without secrets.
    webServer.lastActivity = millis();
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitModuleSettings(resp); });
  });
  asyncServer.on("/networksettings", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    // The response contains the WiFi passphrase.
    if(!webAsync.ensureAuth(request, true)) return;
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitNetworkSettings(resp); });
  });
  asyncServer.on("/mqttsettings", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    // The response contains the MQTT password.
    if(!webAsync.ensureAuth(request, true)) return;
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitMqttSettings(resp); });
  });
  asyncServer.on("/getRadio", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, true)) return;
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitRadio(resp); });
  });
  // Everything the UI needs at startup, in one response. The four separate
  // reads it replaces cost a fresh TCP connection each (the async library
  // answers Connection: close), which is nothing on a LAN but dominates
  // behind a reverse proxy: measured ~800ms apiece there, ~3.2s chained.
  // Same auth as the parts it carries: the shade world needs a session, and
  // the network/MQTT blocks hold the WiFi passphrase and broker password, so
  // they are only included for a config-level session - exactly what
  // /networksettings and /mqttsettings would each have enforced.
  asyncServer.on("/bootstrap", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    bool cfg = webAsync.isAuthenticated(request, true);
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      resp.beginObject();
      webServer.emitModuleSettings(resp, "module");
      webServer.emitController(resp, cfg, "controller");
      if(cfg) {
        webServer.emitNetworkSettings(resp, "network");
        webServer.emitMqttSettings(resp, "mqtt");
      }
      resp.endObject();
    });
  });
  asyncServer.on("/getSecurity", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    // The response contains the password and pin in clear text.
    if(!webAsync.ensureAuth(request, true)) return;
    {
      SomfyGuard guard;
      webServer.buildSecurityJson(g_asyncContent, ASYNC_CONTENT_SIZE);
    }
    request->send(200, "application/json", g_asyncContent);
  });
  // Shades world: same gates and same secret-masking flags as the sync twins.
  asyncServer.on("/controller", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    bool secrets = webAsync.isAuthenticated(request, true);
    asyncSendJson(request, [&](JsonAsyncResponse &resp) { webServer.emitController(resp, secrets); });
  });
  asyncServer.on("/rooms", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      resp.beginArray();
      somfy.toJSONRooms(resp);
      resp.endArray();
    });
  });
  asyncServer.on("/groups", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    bool secrets = webAsync.isAuthenticated(request, true);
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      resp.beginArray();
      somfy.toJSONGroups(resp, secrets);
      resp.endArray();
    });
  });
  // The single-entity reads and the id allocators are unauthenticated on the
  // sync server (secrets are masked by the flag): strict parity here.
  asyncServer.on("/shade", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!request->hasParam("shadeId")) {
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"You must supply a valid shade id.\"}"));
      return;
    }
    bool secrets = webAsync.isAuthenticated(request, true);
    int shadeId = atoi(request->getParam("shadeId")->value().c_str());
    JsonAsyncResponse resp;
    bool found = false;
    {
      SomfyGuard guard;
      SomfyShade *shade = somfy.getShadeById(shadeId);
      if(shade) {
        found = true;
        resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
        resp.beginObject();
        shade->toJSON(resp, secrets);
        resp.endObject();
      }
    }
    if(found) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Shade Id not found.\"}"));
  });
  asyncServer.on("/group", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!request->hasParam("groupId")) {
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"You must supply a valid shade id.\"}"));
      return;
    }
    bool secrets = webAsync.isAuthenticated(request, true);
    int groupId = atoi(request->getParam("groupId")->value().c_str());
    JsonAsyncResponse resp;
    bool found = false;
    {
      SomfyGuard guard;
      SomfyGroup *group = somfy.getGroupById(groupId);
      if(group) {
        found = true;
        resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
        resp.beginObject();
        group->toJSON(resp, secrets);
        resp.endObject();
      }
    }
    if(found) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Group Id not found.\"}"));
  });
  asyncServer.on("/room", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!request->hasParam("roomId")) {
      request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"You must supply a valid room id.\"}"));
      return;
    }
    int roomId = atoi(request->getParam("roomId")->value().c_str());
    JsonAsyncResponse resp;
    bool found = false;
    {
      SomfyGuard guard;
      SomfyRoom *room = somfy.getRoomById(roomId);
      if(room) {
        found = true;
        resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
        resp.beginObject();
        room->toJSON(resp);
        resp.endObject();
      }
    }
    if(found) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Room Id not found.\"}"));
  });
  asyncServer.on("/getNextShade", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      uint8_t shadeId = somfy.getNextShadeId();
      resp.beginObject();
      resp.addElem("shadeId", shadeId);
      resp.addElem("remoteAddress", (uint32_t)somfy.getNextRemoteAddress(shadeId));
      resp.addElem("bitLength", somfy.transceiver.config.type);
      resp.addElem("stepSize", (uint8_t)100);
      resp.addElem("proto", static_cast<uint8_t>(somfy.transceiver.config.proto));
      resp.endObject();
    });
  });
  asyncServer.on("/getNextGroup", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      uint8_t groupId = somfy.getNextGroupId();
      resp.beginObject();
      resp.addElem("groupId", groupId);
      resp.addElem("remoteAddress", (uint32_t)somfy.getNextRemoteAddress(groupId));
      resp.addElem("bitLength", somfy.transceiver.config.type);
      resp.addElem("proto", static_cast<uint8_t>(somfy.transceiver.config.proto));
      resp.endObject();
    });
  });
  asyncServer.on("/getNextRoom", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    asyncSendJson(request, [&](JsonAsyncResponse &resp) {
      resp.beginObject();
      resp.addElem("roomId", somfy.getNextRoomId());
      resp.endObject();
    });
  });
  asyncServer.on("/lang", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    // The UI asks for a specific language; the stored setting is the fallback
    // for anything else that hits this route. Both keys that decide the
    // content - the language and the firmware build - travel in the query, so
    // the answer can be cached hard: a change lands on a different URL. The
    // dictionary is 18KB and was being re-fetched on every page load.
    uint8_t lang = settings.language;
    bool versioned = request->hasParam("v");
    if(request->hasParam("l")) {
      String l = request->getParam("l")->value();
      if(l == "fr") lang = 1;
      else if(l == "de") lang = 2;
      else if(l == "es") lang = 3;
      else if(l == "en") lang = 0;
      else versioned = false; // unknown tag: serve the setting, do not cache it
    }
    const char *file = lang == 1 ? "/locale/fr.json"
      : lang == 2 ? "/locale/de.json"
      : lang == 3 ? "/locale/es.json" : "/locale/en.json";
    serveFastFile(request, file, "application/json", versioned);
  });
  // ---- Phase 3: shade/group commands (the HA-critical mutations). ---------
  asyncServer.on("/shadeCommand", ASYNC_HTTP_GET | ASYNC_HTTP_PUT | ASYNC_HTTP_POST, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    somfy_cmd_req_t cmd;
    if(request->hasParam("shadeId")) {
      cmd.shadeId = atoi(request->getParam("shadeId")->value().c_str());
      if(request->hasParam("command")) cmd.command = translateSomfyCommand(request->getParam("command")->value());
      else if(request->hasParam("target")) cmd.target = atoi(request->getParam("target")->value().c_str());
      if(request->hasParam("repeat")) cmd.repeat = atoi(request->getParam("repeat")->value().c_str());
      if(request->hasParam("stepSize")) cmd.stepSize = atoi(request->getParam("stepSize")->value().c_str());
    }
    else if(asyncBody(request)) {
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, asyncBody(request));
      if(err) { asyncDeserializationError(request, err); return; }
      JsonObject obj = doc.as<JsonObject>();
      if(!obj.containsKey("shadeId")) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No shade id was supplied.\"}")); return; }
      webServer.parseCommandJson(obj, cmd);
    }
    else { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No shade object supplied.\"}")); return; }
    JsonAsyncResponse resp;
    bool ok;
    {
      SomfyGuard guard;
      resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
      ok = webServer.execShadeCommand(cmd, resp);
    }
    if(ok) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Shade with the specified id not found.\"}"));
  }, nullptr, asyncBufferBody);
  asyncServer.on("/tiltCommand", ASYNC_HTTP_GET | ASYNC_HTTP_PUT | ASYNC_HTTP_POST, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    somfy_cmd_req_t cmd;
    if(request->hasParam("shadeId")) {
      cmd.shadeId = atoi(request->getParam("shadeId")->value().c_str());
      if(request->hasParam("command")) cmd.command = translateSomfyCommand(request->getParam("command")->value());
      else if(request->hasParam("target")) cmd.target = atoi(request->getParam("target")->value().c_str());
    }
    else if(asyncBody(request)) {
      DynamicJsonDocument doc(256);
      DeserializationError err = deserializeJson(doc, asyncBody(request));
      if(err) { asyncDeserializationError(request, err); return; }
      JsonObject obj = doc.as<JsonObject>();
      if(!obj.containsKey("shadeId")) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No shade id was supplied.\"}")); return; }
      webServer.parseCommandJson(obj, cmd);
    }
    else { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No shade object supplied.\"}")); return; }
    JsonAsyncResponse resp;
    bool ok;
    {
      SomfyGuard guard;
      resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
      ok = webServer.execTiltCommand(cmd, resp);
    }
    if(ok) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Shade with the specified id not found.\"}"));
  }, nullptr, asyncBufferBody);
  asyncServer.on("/groupCommand", ASYNC_HTTP_GET | ASYNC_HTTP_PUT | ASYNC_HTTP_POST, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    somfy_cmd_req_t cmd;
    if(request->hasParam("groupId")) {
      cmd.groupId = atoi(request->getParam("groupId")->value().c_str());
      if(request->hasParam("command")) cmd.command = translateSomfyCommand(request->getParam("command")->value());
      if(request->hasParam("repeat")) cmd.repeat = atoi(request->getParam("repeat")->value().c_str());
      if(request->hasParam("stepSize")) cmd.stepSize = atoi(request->getParam("stepSize")->value().c_str());
    }
    else if(asyncBody(request)) {
      DynamicJsonDocument doc(256);
      DeserializationError err = deserializeJson(doc, asyncBody(request));
      if(err) { asyncDeserializationError(request, err); return; }
      JsonObject obj = doc.as<JsonObject>();
      if(!obj.containsKey("groupId")) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No group id was supplied.\"}")); return; }
      webServer.parseCommandJson(obj, cmd);
    }
    else { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No group object supplied.\"}")); return; }
    JsonAsyncResponse resp;
    bool ok;
    {
      SomfyGuard guard;
      resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
      ok = webServer.execGroupCommand(cmd, resp);
    }
    if(ok) resp.finish();
    else request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Group with the specified id not found.\"}"));
  }, nullptr, asyncBufferBody);
  asyncServer.on("/repeatCommand", ASYNC_HTTP_GET | ASYNC_HTTP_PUT | ASYNC_HTTP_POST, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(!webAsync.ensureAuth(request, false)) return;
    somfy_cmd_req_t cmd;
    if(request->hasParam("shadeId")) cmd.shadeId = atoi(request->getParam("shadeId")->value().c_str());
    else if(request->hasParam("groupId")) cmd.groupId = atoi(request->getParam("groupId")->value().c_str());
    if(request->hasParam("command")) cmd.command = translateSomfyCommand(request->getParam("command")->value());
    if(request->hasParam("repeat")) cmd.repeat = atoi(request->getParam("repeat")->value().c_str());
    if(request->hasParam("stepSize")) cmd.stepSize = atoi(request->getParam("stepSize")->value().c_str());
    if(cmd.shadeId == 255 && cmd.groupId == 255 && asyncBody(request)) {
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, asyncBody(request));
      if(err) { asyncDeserializationError(request, err); return; }
      JsonObject obj = doc.as<JsonObject>();
      webServer.parseCommandJson(obj, cmd);
    }
    JsonAsyncResponse resp;
    uint8_t code;
    {
      SomfyGuard guard;
      resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
      code = webServer.execRepeatCommand(cmd, resp);
    }
    switch(code) {
      case 0: resp.finish(); break;
      case 1: request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Shade reference could not be found.\"}")); break;
      case 2: request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Group reference could not be found.\"}")); break;
      default: request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"No shade or group id supplied.\"}")); break;
    }
  }, nullptr, asyncBufferBody);
  // ---- Phase 3 batch B: entity mutations through the shared WebRequest ----
  // cores (WebRoutesShades.cpp / WebShades.cpp / Web.cpp). ANY method mask for
  // parity with the sync server.on(path, fn) registrations; the cores do their
  // own method filtering. The guard covers parsing and the somfy work alike.
  #define ASYNC_SHARED_ROUTE(path, corefn) \
    asyncServer.on(path, ASYNC_HTTP_ANY, [](AsyncWebServerRequest *request) { \
      webServer.lastActivity = millis(); \
      WebAsyncRequest req(request); \
      { SomfyGuard guard; webServer.corefn(req); } \
      req.finish(); \
    }, nullptr, asyncBufferBody)
  ASYNC_SHARED_ROUTE("/addRoom", handleAddRoom);
  ASYNC_SHARED_ROUTE("/addShade", handleAddShade);
  ASYNC_SHARED_ROUTE("/addGroup", handleAddGroup);
  ASYNC_SHARED_ROUTE("/groupOptions", handleGroupOptions);
  ASYNC_SHARED_ROUTE("/saveRoom", handleSaveRoom);
  ASYNC_SHARED_ROUTE("/saveShade", handleSaveShade);
  ASYNC_SHARED_ROUTE("/saveGroup", handleSaveGroup);
  ASYNC_SHARED_ROUTE("/setMyPosition", handleSetMyPosition);
  ASYNC_SHARED_ROUTE("/setRollingCode", handleSetRollingCode);
  ASYNC_SHARED_ROUTE("/setPaired", handleSetPaired);
  ASYNC_SHARED_ROUTE("/unpairShade", handleUnpairShade);
  ASYNC_SHARED_ROUTE("/linkRepeater", handleLinkRepeater);
  ASYNC_SHARED_ROUTE("/unlinkRepeater", handleUnlinkRepeater);
  ASYNC_SHARED_ROUTE("/unlinkRemote", handleUnlinkRemote);
  ASYNC_SHARED_ROUTE("/linkRemote", handleLinkRemote);
  ASYNC_SHARED_ROUTE("/linkToGroup", handleLinkToGroup);
  ASYNC_SHARED_ROUTE("/unlinkFromGroup", handleUnlinkFromGroup);
  ASYNC_SHARED_ROUTE("/deleteRoom", handleDeleteRoom);
  ASYNC_SHARED_ROUTE("/deleteShade", handleDeleteShade);
  ASYNC_SHARED_ROUTE("/deleteGroup", handleDeleteGroup);
  ASYNC_SHARED_ROUTE("/roomSortOrder", handleRoomSortOrder);
  ASYNC_SHARED_ROUTE("/shadeSortOrder", handleShadeSortOrder);
  ASYNC_SHARED_ROUTE("/groupSortOrder", handleGroupSortOrder);
  ASYNC_SHARED_ROUTE("/setPositions", handleSetPositions);
  ASYNC_SHARED_ROUTE("/setSensor", handleSetSensor);
  ASYNC_SHARED_ROUTE("/sendRemoteCommand", handleSendRemoteCommand);
  ASYNC_SHARED_ROUTE("/netDiag", handleNetDiag);
  // ---- Phase 3 batch C: system mutations. Long ops (/scanaps, /getReleases)
  // and every upload/download stay sync until phases 4-5.
  ASYNC_SHARED_ROUTE("/login", handleLogin);
  // GET-only for parity with the sync registration.
  asyncServer.on("/setLang", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    WebAsyncRequest req(request);
    { SomfyGuard guard; webServer.handleSetLang(req); }
    req.finish();
  });
  ASYNC_SHARED_ROUTE("/saveSecurity", handleSaveSecurity);
  ASYNC_SHARED_ROUTE("/setgeneral", handleSetGeneral);
  ASYNC_SHARED_ROUTE("/setNetwork", handleSetNetwork);
  ASYNC_SHARED_ROUTE("/setIP", handleSetIP);
  ASYNC_SHARED_ROUTE("/connectwifi", handleConnectWifi);
  ASYNC_SHARED_ROUTE("/connectmqtt", handleConnectMqtt);
  ASYNC_SHARED_ROUTE("/saveRadio", handleSaveRadio);
  ASYNC_SHARED_ROUTE("/clearRfStats", handleClearRfStats);
  ASYNC_SHARED_ROUTE("/restoreRfStats", handleRestoreRfStats);
  ASYNC_SHARED_ROUTE("/setGuidedRssi", handleSetGuidedRssi);
  ASYNC_SHARED_ROUTE("/beginFrequencyScan", handleBeginFrequencyScan);
  ASYNC_SHARED_ROUTE("/endFrequencyScan", handleEndFrequencyScan);
  ASYNC_SHARED_ROUTE("/reboot", handleReboot);
  ASYNC_SHARED_ROUTE("/cancelFirmware", handleCancelFirmware);
  ASYNC_SHARED_ROUTE("/recoverFilesystem", handleRecoverFilesystem);
  #undef ASYNC_SHARED_ROUTE
  // ---- Phase 4: file downloads (GET) and uploads (POST). -----------------
  // Streamed reads of the raw shade config; both expose remote addresses and
  // rolling codes, so they are auth-gated like the sync twins.
  asyncServer.on("/shades.cfg", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(git.lockFS) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Filesystem update in progress\"}")); return; }
    if(!webAsync.ensureAuth(request, true)) return;
    // handleStreamFile answers a 500 "Error opening file" on a missing file, not
    // send(fs, path)'s 404; match it for parity.
    if(!LittleFS.exists("/shades.cfg")) { request->send(500, "text/plain", "Error opening file"); return; }
    request->send(LittleFS, "/shades.cfg", "text/plain");
  });
  asyncServer.on("/shades.tmp", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(git.lockFS) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Filesystem update in progress\"}")); return; }
    if(!webAsync.ensureAuth(request, true)) return;
    if(!LittleFS.exists("/shades.tmp")) { request->send(500, "text/plain", "Error opening file"); return; }
    request->send(LittleFS, "/shades.tmp", "text/plain");
  });
  // Discovery document: unauthenticated on the sync server too. SSDP.schema()
  // emits a whole raw HTTP response (status line + headers + XML) meant for the
  // socket; capture it, strip the header block, and send just the XML so the
  // async framework does not double-wrap the headers.
  asyncServer.on("/upnp.xml", ASYNC_HTTP_GET, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    SchemaCapture cap;
    SSDP.schema(cap);
    int sep = cap.out.indexOf("\r\n\r\n");
    request->send(200, "text/xml", sep >= 0 ? cap.out.substring(sep + 4) : cap.out);
  });
  // Config backup: writes /controller.backup then streams it. The file holds
  // the WiFi passphrase by design, so it is config-gated.
  asyncServer.on("/backup", ASYNC_HTTP_ANY, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(git.lockFS) { request->send(503, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Filesystem update in progress\"}")); return; }
    if(!webAsync.ensureAuth(request, true)) return;
    bool attach = true;
    if(request->hasParam("attach")) attach = toBoolean(request->getParam("attach")->value().c_str(), attach);
    {
      SomfyGuard guard;
      somfy.writeBackup();
    }
    if(!LittleFS.exists("/controller.backup")) { request->send(500, "text/plain", F("Err: File")); return; }
    AsyncWebServerResponse *response = request->beginResponse(LittleFS, "/controller.backup", "text/plain");
    if(attach) {
      Timestamp ts;
      char *iso = ts.getISOTime();
      for(char *p = iso; *p; p++) {
        if(*p == '.') { *p = '\0'; break; }
        if(*p == ':') *p = '_';
      }
      response->addHeader(F("Content-Disposition"), String(F("attachment; filename=\"ESPSomfyRTS ")) + iso + F(".backup\""));
      response->addHeader(F("Access-Control-Expose-Headers"), F("Content-Disposition"));
    }
    request->send(response);
  });
  // Firmware / filesystem OTA. The completion handler answers and arms the
  // reboot; the upload handler does the flashing under the OTA gate.
  asyncServer.on("/updateFirmware", ASYNC_HTTP_POST,
    [](AsyncWebServerRequest *request) {
      webServer.lastActivity = millis();
      if(!webAsync.ensureAuth(request, true)) return;
      asyncOtaRespond(request, false);
    },
    [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
      asyncOtaUpload(request, index, data, len, final, false);
    });
  asyncServer.on("/updateApplication", ASYNC_HTTP_POST,
    [](AsyncWebServerRequest *request) {
      webServer.lastActivity = millis();
      if(!webAsync.ensureAuth(request, true)) return;
      asyncOtaRespond(request, true);
    },
    [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
      asyncOtaUpload(request, index, data, len, final, true);
    });
  // Shade-config upload: an ordinary LittleFS file, header-sniffed and capped,
  // loaded (validated) at the end. No reboot.
  asyncServer.on("/updateShadeConfig", ASYNC_HTTP_POST,
    [](AsyncWebServerRequest *request) {
      webServer.lastActivity = millis();
      if(git.lockFS) { request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Filesystem update in progress\"}")); return; }
      if(!webAsync.ensureAuth(request, true)) return;
      request->send(200, "application/json", "{\"status\":\"ERROR\",\"desc\":\"Updating Shade Config: \"}");
    },
    [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
      asyncShadeConfigUpload(request, index, data, len, final);
    });
  // Backup restore: uploads the file to /shades.tmp then, in the completion
  // handler, applies it and reboots. The 'data' form field carries the
  // restore options.
  asyncServer.on("/restore", ASYNC_HTTP_POST,
    [](AsyncWebServerRequest *request) {
      webServer.lastActivity = millis();
      if(!webAsync.ensureAuth(request, true)) return;
      bool mine;
      { SomfyGuard guard; mine = request == g_uploadOwner && webServer.uploadSuccess; }
      if(mine) {
        restore_options_t opts;
        if(request->hasParam("data", true)) {
          StaticJsonDocument<256> doc;
          DeserializationError err = deserializeJson(doc, request->getParam("data", true)->value());
          if(err) { asyncDeserializationError(request, err); return; }
          JsonObject obj = doc.as<JsonObject>();
          opts.fromJSON(obj);
        }
        else opts.shades = true;
        // Judge the file before answering: a refused one changes nothing, so the
        // client must hear about it and there is nothing to reboot for.
        bool readable;
        {
          SomfyGuard guard;
          readable = ShadeConfigFile::canRestore("/shades.tmp");
        }
        if(!readable) {
          request->send(422, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"This backup cannot be read by this firmware. Nothing was changed.\"}"));
          return;
        }
        request->send(200, "application/json", "{\"status\":\"Success\",\"desc\":\"Restoring Shade settings\"}");
        {
          SomfyGuard guard;
          ShadeConfigFile::restore(&somfy, "/shades.tmp", opts);
        }
        rebootDelay.reboot = true;
        rebootDelay.rebootTime = millis() + 1000;
      }
      else request->send(400, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Restore upload refused or incomplete\"}"));
    },
    [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
      asyncRestoreUpload(request, index, data, len, final);
    });
  // ---- Phase 5: blocking network long-ops, run inline in async_tcp (see the
  // stack bump in platformio.ini). git ops claim git.status so git.loop() will
  // not launch its own concurrent check; the big GitRepo lives on the heap to
  // spare the task stack for the TLS session. -----------------------------
  asyncServer.on("/scanaps", ASYNC_HTTP_ANY, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(request->method() == ASYNC_HTTP_OPTIONS) { request->send(200, "text/plain", "OK"); return; }
    // The response echoes the current WiFi passphrase's SSID and details.
    if(!webAsync.ensureAuth(request, true)) return;
    if(net.softAPOpened) WiFi.disconnect(false);
    int n = WiFi.scanNetworks(false, true); // blocking (~seconds) in async_tcp
    JsonAsyncResponse resp;
    resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
    resp.beginObject();
    resp.beginObject("connected");
    resp.addElem("name", settings.WIFI.ssid);
    resp.addElem("strength", (int32_t)WiFi.RSSI());
    resp.addElem("channel", (int32_t)WiFi.channel());
    resp.endObject();
    resp.beginArray("accessPoints");
    for(int i = 0; i < n; ++i) {
      if(WiFi.SSID(i).length() == 0 || WiFi.RSSI(i) < -95) continue; // hidden/too weak to join
      resp.beginObject();
      resp.addElem("name", WiFi.SSID(i).c_str());
      resp.addElem("channel", (int32_t)WiFi.channel(i));
      resp.addElem("strength", (int32_t)WiFi.RSSI(i));
      resp.addElem("macAddress", WiFi.BSSIDstr(i).c_str());
      resp.endObject();
    }
    resp.endArray();
    resp.endObject();
    resp.finish();
  });
  asyncServer.on("/getReleases", ASYNC_HTTP_ANY, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(request->method() == ASYNC_HTTP_OPTIONS) { request->send(200, "text/plain", "OK"); return; }
    if(!webAsync.ensureAuth(request, false)) return;
    // A blocking GitHub fetch would delay a shade's STOP if one is travelling.
    bool idle;
    { SomfyGuard guard; idle = somfy.allIdle(); }
    if(!idle) { request->send(503, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Busy: a shade is moving\"}")); return; }
    // Claim the git state machine so git.loop() skips its own check for now. The
    // request itself runs in loop(): see GitUpdater::fetchReleases().
    git.status = GIT_STATUS_CHECK;
    const int16_t err = git.fetchReleases();
    if(err == 0) git.setCurrentRelease(git.fetched);
    git.status = GIT_STATUS_READY;
    if(err != 0) {
      // The code says why: an HTTP status from GitHub (403: rate limit) or a negative
      // client error (connection, TLS), with the largest free block for the latter.
      char body[128];
      snprintf(body, sizeof(body), "{\"status\":\"ERROR\",\"desc\":\"Error communicating with Github.\",\"code\":%d,\"tls\":%d,\"heapBefore\":%u}", err, git.fetched.tlsError, (unsigned)git.fetched.heapBefore);
      request->send(502, "application/json", body);
      return;
    }
    JsonAsyncResponse resp;
    resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
    resp.beginObject();
    git.fetched.toJSON(resp);
    resp.endObject();
    resp.finish();
  });
  asyncServer.on("/downloadFirmware", ASYNC_HTTP_ANY, [](AsyncWebServerRequest *request) {
    webServer.lastActivity = millis();
    if(request->method() == ASYNC_HTTP_OPTIONS) { request->send(200, "text/plain", "OK"); return; }
    if(!webAsync.ensureAuth(request, true)) return;
    // A version given as such (the interface and Home Assistant send one) is
    // installed as named; only "latest" and "main" need the release list.
    char tag[sizeof(git.targetRelease)];
    if(request->hasParam("ver") && releaseTag(request->getParam("ver")->value().c_str(), tag, sizeof(tag))) {
      if(git.status != GIT_STATUS_READY) { request->send(503, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"The board is checking for or installing an update: try again in a moment.\"}")); return; }
      strlcpy(git.targetRelease, tag, sizeof(git.targetRelease));
      git.status = GIT_AWAITING_UPDATE;
      char body[96];
      snprintf(body, sizeof(body), "{\"name\":\"%s\",\"version\":{\"name\":\"%s\"}}", tag, tag);
      request->send(200, "application/json", body);
      return;
    }
    git.status = GIT_STATUS_CHECK;
    // The request runs in loop(): see GitUpdater::fetchReleases().
    GitRepo *repo = &git.fetched;
    GitRelease *rel = nullptr;
    const int16_t err = git.fetchReleases();
    if(err == 0) {
      if(request->hasParam("ver")) {
        String ver = request->getParam("ver")->value();
        if(ver == "latest") rel = &repo->releases[0];
        else if(ver == "main") rel = &repo->releases[GIT_MAX_RELEASES];
        else {
          for(uint8_t i = 0; i < GIT_MAX_RELEASES; i++) {
            if(repo->releases[i].id == 0) continue;
            if(strcmp(repo->releases[i].name, ver.c_str()) == 0 ||
               strcmp(repo->releases[i].version.name, ver.c_str()) == 0) rel = &repo->releases[i];
          }
        }
        if(rel) {
          JsonAsyncResponse resp;
          resp.begin(request, g_asyncContent, ASYNC_CONTENT_SIZE);
          resp.beginObject();
          rel->toJSON(resp);
          resp.endObject();
          strcpy(git.targetRelease, rel->version.name[0] ? rel->version.name : rel->name);
          // Hand the actual download to git.loop() (the flash write stays in
          // the loop task); leaving READY here would let the check re-fire.
          git.status = GIT_AWAITING_UPDATE;
          resp.finish();
        }
        else { git.status = GIT_STATUS_READY; request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Release not found in repo.\"}")); }
      }
      else { git.status = GIT_STATUS_READY; request->send(500, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Release version not supplied.\"}")); }
    }
    else { git.status = GIT_STATUS_READY; request->send(502, "application/json", F("{\"status\":\"ERROR\",\"desc\":\"Error communicating with Github.\"}")); }
  });
  // Twin of the sync handleNotFound: same OPTIONS shortcut, same 404 text.
  asyncServer.onNotFound([](AsyncWebServerRequest *request) {
    if(request->method() == ASYNC_HTTP_OPTIONS) {
      request->send(200, "text/plain", "OK");
      return;
    }
    request->send(404, "text/plain", "404: Not Found");
  });
  asyncServer.begin();
  Serial.printf("Async web server started on port %u\n", PORT);
}
