// BTL Print Bridge
// Turns an ESP32-S3 into a Wi-Fi print server for a USB label printer.
//
//  * Network printing: computers add it as a TCP/IP printer on port 9100 and use the
//    printer's normal driver. The bridge passes the driver's bytes straight to the
//    printer over USB, so it works with most USB printers (ZPL, TSPL, EPL, raster...).
//  * Print queue (optional): polls an HTTPS URL for ready-to-print jobs (for example
//    shipping labels in ZPL) and prints them automatically.
//  * Saved fliers: save any print job to the board, then a physical button (or the page)
//    prints one copy, no computer needed.
//  * Setup page at http://btl-printer-XXXX.local or the IP shown on the serial monitor.
//
// Board: ESP32-S3 with native USB (e.g. ESP32-S3-DevKitC-1 N16R8).
// Printer plugs into the board's native "USB" port; flash and power through the "UART" port.
// MIT License - see LICENSE.

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <FFat.h>
#include <Update.h>
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"
#include "usb/usb_host.h"
#include <esp_now.h>
#include "png_label.h"
#if __has_include("esp32s3/rom/miniz.h")
#include "esp32s3/rom/miniz.h"   // the chip's built-in inflate (tinfl), used to decode PNG labels
#else
#include "rom/miniz.h"
#endif
#include "config.h"
#include "numwords.h"
#include "say_page.h"         // the phone page
#include "voice_pc.h"         // recordings from an ear board for the PC helper (Whisper)
#define FL_ALLOC(n) ps_malloc(n)
#define FL_REALLOC(p, n) ps_realloc(p, n)
#include "flier_lang.h"       // saved fliers in the other printer language (ZPL <-> TSPL)
#include "improv_serial.h"
#include "qrcodegen.h"          // QR codes for the Wi-Fi guest label (Project Nayuki, MIT)
// Smooth text for the bridge's own labels (voice, buttons): stb_truetype (Sean Barrett, MIT / public domain)
// drawing Atkinson Hyperlegible Bold (SIL OFL 1.1). Glyph pictures go in PSRAM.
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_malloc(x, u) ((void)(u), ps_malloc(x))
#define STBTT_free(x, u) ((void)(u), free(x))
#include "stb_truetype.h"
#include "label_font.h"
#include <time.h>
#include "mbedtls/sha256.h"       // Wi-Fi setup over USB from the web installer (Improv protocol)

#define FIRMWARE_VERSION "1.39.0"
ImprovSerial improv(Serial);
extern String cfgSsid, cfgPass;
void saveSettings();
void logEvent(const String &s);
struct MediaFix { uint8_t m = 0; uint32_t fixed = 0; };  // state for fixZplMedia(); defined up here so Arduino's generated prototypes see it
bool restartSoon = false;
uint32_t restartAt = 0;

// Called by the web installer with the Wi-Fi name and password the user typed.
bool improvConnect(const char *ssid, const char *password) {
  WiFi.mode(WIFI_AP_STA);
  WiFi.begin(ssid, password);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(250);
  if (WiFi.status() != WL_CONNECTED) return false;
  cfgSsid = ssid; cfgPass = password;
  saveSettings();
  logEvent("Wi-Fi set over USB: " + cfgSsid + " " + WiFi.localIP().toString());
  restartSoon = true; restartAt = millis() + 4000;  // restart into normal mode after the installer shows "connected"
  return true;
}

// ---------------------------------------------------------------- settings
Preferences prefs;
String cfgSsid, cfgPass, cfgQueueUrl, cfgQueueToken;
String cfgTravelSsid, cfgTravelPass;   // optional second network (a phone hotspot), used when the home Wi-Fi isn't around
bool onTravelWifi = false;
String cfgLang = "zpl";  // printer language for queued picture labels: "zpl" or "tspl"
bool cfgOffNotice = true;  // print a notice label when orders can't come through for 2 hours

void loadSettings() {
  prefs.begin("bridge", true);
  cfgSsid = prefs.getString("ssid", "");
  cfgPass = prefs.getString("pass", "");
  cfgTravelSsid = prefs.getString("tssid", "");
  cfgTravelPass = prefs.getString("tpass", "");
  cfgQueueUrl = prefs.getString("qurl", "");
  cfgQueueToken = prefs.getString("qtok", "");
  cfgLang = prefs.getString("lang", "zpl");
  cfgOffNotice = prefs.getBool("offnote", true);
  prefs.end();
}

void saveSettings() {
  prefs.begin("bridge", false);
  prefs.putString("ssid", cfgSsid);
  prefs.putString("pass", cfgPass);
  prefs.putString("tssid", cfgTravelSsid);
  prefs.putString("tpass", cfgTravelPass);
  prefs.putString("lang", cfgLang);
  prefs.putString("qurl", cfgQueueUrl);
  prefs.putString("qtok", cfgQueueToken);
  prefs.putBool("offnote", cfgOffNotice);
  prefs.end();
}

// ---------------------------------------------------------------- printer language
// Label printers speak ZPL or TSPL, and one sent the wrong language just ignores the job (or prints
// garbage), with no error. So the bridge remembers the language for each printer it has seen (by its USB
// ID), knows a few printers by heart, and asks once (on its page) for any other new printer.
struct KnownPrinter { uint16_t vid, pid; const char *lang; const char *name; };
static const KnownPrinter KNOWN_PRINTERS[] = {
  {0x2E3C, 0x5760, "tspl", "Phomemo PM-241"},   // tested: TSPL only
};
extern uint16_t usbVid, usbPid;
extern volatile bool printerReady;
extern bool langAsk;
void logEvent(const String &msg);
static String langKey() { char k[12]; snprintf(k, sizeof k, "l%04x%04x", usbVid, usbPid); return String(k); }
static void savePrinterLang() {             // remember cfgLang for the printer plugged in now
  saveSettings();
  if (!printerReady || !usbVid) return;
  prefs.begin("bridge", false); prefs.putString(langKey().c_str(), cfgLang); prefs.end();
  langAsk = false;
}
void setPrinterLang(const String &l, const String &why) {   // a choice made by the person
  if (l != "zpl" && l != "tspl") return;
  bool changed = l != cfgLang;
  cfgLang = l;
  savePrinterLang();
  if (changed) logEvent("Printer language set to " + String(l == "tspl" ? "TSPL" : "ZPL") + " (" + why + ")");
}
void applyPrinterLang() {                   // called from loop() after a printer connects
  if (!printerReady || !usbVid) return;
  String key = langKey(), saved;
  prefs.begin("bridge", true); if (prefs.isKey(key.c_str())) saved = prefs.getString(key.c_str(), ""); prefs.end();
  String want; String why;
  if (saved == "zpl" || saved == "tspl") { want = saved; why = "remembered for this printer"; }
  else for (const KnownPrinter &k : KNOWN_PRINTERS)
    if (k.vid == usbVid && k.pid == usbPid) { want = k.lang; why = String("known printer: ") + k.name; }
  if (!want.length()) { langAsk = true; logEvent("New printer: check its language on the bridge page (set to " + String(cfgLang == "tspl" ? "TSPL" : "ZPL") + " for now)"); return; }
  langAsk = false;
  if (want != cfgLang) { cfgLang = want; saveSettings(); logEvent("Printer language set to " + String(want == "tspl" ? "TSPL" : "ZPL") + " (" + why + ")"); }
  if (!saved.length()) { prefs.begin("bridge", false); prefs.putString(key.c_str(), want); prefs.end(); }
}

// ---------------------------------------------------------------- status
volatile bool printerReady = false;
String printerName = "none";
String printerModel = "";        // the printer's own name from USB, e.g. "PM-241"
uint16_t usbVid = 0, usbPid = 0;  // of the connected printer, used to pick the Windows driver
volatile bool langCheckPending = false;  // a printer just connected: pick its language in loop()
bool langAsk = false;                    // the connected printer's language hasn't been confirmed yet
bool shareAsk = false;                   // offer to share the printer's language (once per printer) after it was confirmed
uint32_t jobsPrinted = 0;
String lastEvent = "Starting";
String hostName;  // e.g. "btl-printer-3fa2": unique per board, so several bridges can share one network
String factoryName;  // the board's own name from its chip ID. hostName differs only after it took over a replaced board's name

// A board name it may use: "btl-printer-" plus lowercase letters, digits or dashes (it becomes NAME.local).
bool validHost(const String &h) {
  String pre = String(BRIDGE_NAME) + "-";
  if (!h.startsWith(pre) || h.length() <= pre.length() || h.length() > 31 || h.endsWith("-")) return false;
  for (size_t i = 0; i < h.length(); i++) { char c = h[i]; if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false; }
  return true;
}
// Saves the name to use from the next restart; "" (or the board's own name) means its own name.
void setHostPref(const String &h) {
  Preferences p; p.begin("bridge", false);
  if (h.length() && h != factoryName) p.putString("host", h); else p.remove("host");
  p.end();
}
String urlEnc(const String &s) {
  String o; char b[4];
  for (size_t i = 0; i < s.length(); i++) { char c = s[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') o += c; else { snprintf(b, sizeof b, "%%%02X", (uint8_t)c); o += b; } }
  return o;
}


// ---------------------------------------------------------------- troubleshooting log
// The last LOG_LINES events, kept in memory and shown on the page so people can copy them into a
// bug report. They're also saved to storage a few seconds later (serviceLogFile), so a restart or
// unplugging doesn't lose what happened before it. Never holds the Wi-Fi name or password, the queue
// URL or token, or the contents of any print job: only what happened, when, and how big.
#define LOG_LINES 80
#define LOG_CHARS 100
static char logText[LOG_LINES][LOG_CHARS];
static uint32_t logAt[LOG_LINES];
static uint16_t logNext = 0, logCount = 0;
static uint32_t logTotal = 0;   // lines ever added since start (line t sits at logText[t % LOG_LINES])
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

// Adds a line to the log only (safe to call from any task).
void logNote(const char *s) {
  portENTER_CRITICAL(&logMux);
  strlcpy(logText[logNext], s, LOG_CHARS);
  logAt[logNext] = millis();
  logNext = (logNext + 1) % LOG_LINES;
  if (logCount < LOG_LINES) logCount++;
  logTotal++;
  portEXIT_CRITICAL(&logMux);
}

// Adds a line to the log and shows it as "Last event" on the page.
void logEvent(const String &s) {
  lastEvent = s;
  Serial.println(s);
  String t = s;
  if (cfgSsid.length()) t.replace(cfgSsid, "(Wi-Fi name)");
  if (cfgTravelSsid.length()) t.replace(cfgTravelSsid, "(travel Wi-Fi name)");
  logNote(t.c_str());
}

static String upTime(uint32_t ms) {
  uint32_t sec = ms / 1000; char b[24];
  if (sec >= 86400) snprintf(b, sizeof b, "%ud %02u:%02u:%02u", (unsigned)(sec / 86400), (unsigned)(sec / 3600 % 24), (unsigned)(sec / 60 % 60), (unsigned)(sec % 60));
  else snprintf(b, sizeof b, "%02u:%02u:%02u", (unsigned)(sec / 3600), (unsigned)(sec / 60 % 60), (unsigned)(sec % 60));
  return b;
}

// Freeze guard. If the main loop stops running for FREEZE_SECONDS (a bug, or a printer or network call
// that never returns), the chip's watchdog restarts the board by itself, so the buttons and the page
// come back without anyone unplugging it. `stage` says what the loop was doing; it is kept in memory
// that survives that kind of restart, so the next log can say where it froze.
#define FREEZE_SECONDS 180
RTC_NOINIT_ATTR static char stage[28];
RTC_NOINIT_ATTR static uint32_t stageMagic;

// Backup freeze guard. The watchdog above runs on the chip's normal clock and needs its interrupts to work.
// If the whole chip locks up (both cores stuck, or a power dip that leaves it half-alive), it can't fire.
// The RTC watchdog runs on the chip's separate always-on clock and resets everything when it isn't fed
// for BACKUP_FREEZE_SECONDS. It's longer than FREEZE_SECONDS, so the normal guard (which logs where it
// froze) always gets the first go.
#define BACKUP_FREEZE_SECONDS 240
static wdt_hal_context_t rtcDog = RWDT_HAL_CONTEXT_DEFAULT();
static bool rtcDogOn = false;
static void backupDogStart() {
  uint32_t ticks = (uint32_t)((uint64_t)BACKUP_FREEZE_SECONDS * rtc_clk_slow_freq_get_hz());
  wdt_hal_write_protect_disable(&rtcDog);
  wdt_hal_config_stage(&rtcDog, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
  wdt_hal_enable(&rtcDog);
  wdt_hal_write_protect_enable(&rtcDog);
  rtcDogOn = true;
}
static inline void backupDogFeed() {
  if (!rtcDogOn) return;
  wdt_hal_write_protect_disable(&rtcDog); wdt_hal_feed(&rtcDog); wdt_hal_write_protect_enable(&rtcDog);
}
static inline void feedDogs() { esp_task_wdt_reset(); backupDogFeed(); }
static inline void at(const char *where) { strlcpy(stage, where, sizeof stage); stageMagic = 0xB71F00D5; feedDogs(); }

static const char *restartReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power was plugged in";
    case ESP_RST_SW: return "restarted itself (settings saved, update, or install)";
    case ESP_RST_PANIC: return "CRASH";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: return "FROZE and was restarted (watchdog)";
    case ESP_RST_WDT: return "FROZE completely and the backup watchdog restarted it (often weak power)";
    case ESP_RST_BROWNOUT: return "POWER DIP (weak USB power or cable)";
    case ESP_RST_EXT: return "reset button";
    default: return "other";
  }
}

// ---------------------------------------------------------------- USB host (printer)
// Minimal driver: find the first bulk OUT endpoint (prefer interface class 7 = printer),
// claim it, and send bytes to it. The printer's own language is never interpreted.
static usb_host_client_handle_t clientHdl = nullptr;
static usb_device_handle_t devHdl = nullptr;
static uint8_t outEp = 0, claimedIntf = 0xFF;
static volatile uint8_t pendingAddr = 0;
static volatile bool devGone = false;
static SemaphoreHandle_t xferDone;
static SemaphoreHandle_t usbLock;
static usb_transfer_t *xfer = nullptr;
static volatile bool xferOk = false;

static void clientEventCb(const usb_host_client_event_msg_t *msg, void *arg) {
  if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) pendingAddr = msg->new_dev.address;
  else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) devGone = true;
}

static volatile int xferStatus = 0, xferSent = 0;
volatile bool printerTrouble = false;   // the last print job failed over USB (light goes red until one works)
static void xferCb(usb_transfer_t *t) {
  xferStatus = t->status; xferSent = t->actual_num_bytes;
  xferOk = (t->status == USB_TRANSFER_STATUS_COMPLETED);
  xSemaphoreGive(xferDone);
}

static void closePrinter() {
  printerReady = false;
  if (devHdl) {
    if (claimedIntf != 0xFF) usb_host_interface_release(clientHdl, devHdl, claimedIntf);
    usb_host_device_close(clientHdl, devHdl);
  }
  devHdl = nullptr; claimedIntf = 0xFF; outEp = 0; printerName = "none"; printerModel = "";
}

// USB string descriptors are UTF-16; keep the plain ASCII characters.
static String usbStr(const usb_str_desc_t *d) {
  String o; if (!d) return o;
  int n = (d->bLength - 2) / 2;
  for (int i = 0; i < n; i++) { uint16_t c = d->wData[i]; if (c >= 32 && c < 127) o += (char)c; }
  o.trim(); return o;
}

static void openPrinter(uint8_t addr) {
  if (usb_host_device_open(clientHdl, addr, &devHdl) != ESP_OK) { logEvent("USB: couldn't open device"); return; }
  const usb_config_desc_t *cfg;
  if (usb_host_get_active_config_descriptor(devHdl, &cfg) != ESP_OK) { closePrinter(); return; }

  // Walk the descriptors by hand: interface (type 4) then its endpoints (type 5).
  const uint8_t *p = (const uint8_t *)cfg, *end = p + cfg->wTotalLength;
  int curIntf = -1, curAlt = 0, curClass = -1;
  int bestIntf = -1, bestAlt = 0, bestEp = 0; bool bestIsPrinter = false;
  while (p < end && p[0] >= 2) {
    if (p[1] == 0x04) { curIntf = p[2]; curAlt = p[3]; curClass = p[5]; }
    else if (p[1] == 0x05 && curIntf >= 0) {
      uint8_t addrEp = p[2], attr = p[3];
      bool bulkOut = ((attr & 0x03) == 0x02) && !(addrEp & 0x80);
      bool isPrinter = (curClass == 0x07);
      if (bulkOut && (bestIntf < 0 || (isPrinter && !bestIsPrinter))) {
        bestIntf = curIntf; bestAlt = curAlt; bestEp = addrEp; bestIsPrinter = isPrinter;
      }
    }
    p += p[0];
  }
  if (bestIntf < 0) { logEvent("USB: device has no bulk OUT endpoint (not a printer?)"); closePrinter(); return; }
  if (usb_host_interface_claim(clientHdl, devHdl, bestIntf, bestAlt) != ESP_OK) { logEvent("USB: couldn't claim interface"); closePrinter(); return; }
  claimedIntf = bestIntf; outEp = bestEp;

  const usb_device_desc_t *dd;
  usb_host_get_device_descriptor(devHdl, &dd);
  usb_device_info_t info = {};
  printerModel = "";
  if (usb_host_device_info(devHdl, &info) == ESP_OK) {
    printerModel = usbStr(info.str_desc_product);
    if (printerModel.isEmpty()) printerModel = usbStr(info.str_desc_manufacturer);
  }
  if (printerModel.length() > 40) printerModel = printerModel.substring(0, 40);
  char buf[48];
  snprintf(buf, sizeof buf, "USB %04X:%04X", dd->idVendor, dd->idProduct);
  printerName = printerModel.length() ? printerModel + " (" + buf + ")" : String(buf) + (bestIsPrinter ? " (printer)" : "");
  usbVid = dd->idVendor; usbPid = dd->idProduct;
  printerReady = true; printerTrouble = false; langCheckPending = true; shareAsk = false;
  logEvent("Printer connected: " + printerName);
  { char b[LOG_CHARS]; snprintf(b, sizeof b, "USB: using interface %d (%s), endpoint 0x%02X, %s speed", bestIntf, bestIsPrinter ? "printer class" : "not printer class",
             bestEp, info.speed == USB_SPEED_HIGH ? "high" : info.speed == USB_SPEED_FULL ? "full" : "low"); logNote(b); }
}

static void usbHostTask(void *) {
  usb_host_config_t hc = {};
  hc.skip_phy_setup = false;
  hc.intr_flags = ESP_INTR_FLAG_LEVEL1;
  ESP_ERROR_CHECK(usb_host_install(&hc));
  while (true) {
    uint32_t flags;
    usb_host_lib_handle_events(portMAX_DELAY, &flags);
    if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
  }
}

static void usbClientTask(void *) {
  usb_host_client_config_t cc = {};
  cc.is_synchronous = false;
  cc.max_num_event_msg = 5;
  cc.async.client_event_callback = clientEventCb;
  cc.async.callback_arg = nullptr;
  while (usb_host_client_register(&cc, &clientHdl) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
  usb_host_transfer_alloc(USB_CHUNK_BYTES, 0, &xfer);
  while (true) {
    usb_host_client_handle_events(clientHdl, pdMS_TO_TICKS(20));
    if (pendingAddr) {
      uint8_t a = pendingAddr; pendingAddr = 0;
      xSemaphoreTake(usbLock, portMAX_DELAY);
      if (!devHdl) openPrinter(a);
      xSemaphoreGive(usbLock);
    }
    if (devGone) {
      devGone = false;
      xSemaphoreTake(usbLock, portMAX_DELAY);
      closePrinter();
      xSemaphoreGive(usbLock);
      logEvent("Printer unplugged");
    }
  }
}

// Send bytes to the printer, chunked. Returns false if the printer isn't there or a transfer fails.
// ---------------------------------------------------------------- status light
const uint8_t ledPins[] = LED_PINS;
void ledSet(uint8_t r, uint8_t g, uint8_t b) {
  static uint32_t cur = 0xFFFFFFFF;
  uint32_t want = (r << 16) | (g << 8) | b;
  if (want == cur) return;
  cur = want;
  for (uint8_t pin : ledPins) rgbLedWrite(pin, r, g, b);
}

// "Reprint the last label": while a label from the computer, the page or the queue is going to
// the printer, a copy is kept in memory (never in storage; it's gone when the board restarts).
// Only done when a button is set to reprint. Fliers and test labels aren't recorded.
#define LAST_JOB_MAX (700 * 1024)
uint8_t *lastJob = nullptr;
size_t lastLen = 0;
bool lastRec = false, lastFresh = false, lastOver = false, lastValid = false;
volatile int reprintPending = 0;        // how many reprints a button asked for
#define MAX_CLICKS 20                   // most copies a wired button counts (a bouncing key can't run off a roll)
uint32_t blinkUntil = 0;                // status light flashes white while > millis(): one flash per counted click
uint32_t redUntil = 0, greenUntil = 0;   // green flash: a counter was reset
uint32_t redUntilUnused = 0;                  // status light flashes red: a button asked for a flier slot that's empty
bool booting = true;                    // still starting up (joining Wi-Fi): status light shows cyan

bool printerWrite(const uint8_t *data, size_t len) {
  if (lastRec && lastJob) {
    if (lastFresh) { lastLen = 0; lastOver = false; lastValid = false; lastFresh = false; }
    if (lastLen + len <= LAST_JOB_MAX) { memcpy(lastJob + lastLen, data, len); lastLen += len; } else lastOver = true;
  }
  if (!printerReady) return false;
  ledSet(0, 0, LED_BRIGHTNESS);  // blue while printing
  xSemaphoreTake(usbLock, portMAX_DELAY);
  bool ok = true;
  int tries = 0, waits = 0;
  while (len && ok && printerReady) {
    feedDogs();                          // slow but still trying: not a freeze (each try gives up by itself)
    // After a failed transfer, carry on in small pieces: gentler on a marginal cable or adapter.
    size_t n = len > USB_CHUNK_BYTES ? USB_CHUNK_BYTES : len;
    if (tries && n > 1024) n = 1024;
    memcpy(xfer->data_buffer, data, n);
    xfer->num_bytes = n;
    xfer->device_handle = devHdl;
    xfer->bEndpointAddress = outEp;
    xfer->callback = xferCb;
    xfer->context = nullptr;
    xfer->timeout_ms = 10000;
    if (usb_host_transfer_submit(xfer) != ESP_OK) { ok = false; logNote("USB: printer refused the data (submit failed)"); break; }
    if (xSemaphoreTake(xferDone, pdMS_TO_TICKS(15000)) != pdTRUE) {
      // The printer is connected but not taking data. Cancel the stuck transfer to learn how much it took.
      usb_host_endpoint_halt(devHdl, outEp);
      usb_host_endpoint_flush(devHdl, outEp);
      bool got = xSemaphoreTake(xferDone, pdMS_TO_TICKS(2000)) == pdTRUE;
      usb_host_endpoint_clear(devHdl, outEp);
      int took = got ? constrain((int)xferSent, 0, (int)n) : 0;
      char w[LOG_CHARS];
      snprintf(w, sizeof w, "USB: printer took %d of %u bytes, then accepted nothing for 15 s", took, (unsigned)n);
      logNote(w);
      if (got && took > 0 && ++waits <= 20) { data += took; len -= took; continue; }   // slow but moving: keep going
      logNote("USB: giving up. Is the printer paused, out of labels, lid open, or showing an error light?");
      ok = false; break;
    }
    if (xferOk) { data += n; len -= n; continue; }
    int st = xferStatus, sent = constrain((int)xferSent, 0, (int)n);
    const char *why = st == USB_TRANSFER_STATUS_ERROR ? "no answer or signal errors (cable, adapter, or the printer isn't getting 5 V)"
                    : st == USB_TRANSFER_STATUS_STALL ? "the printer refused it (stall)"
                    : st == USB_TRANSFER_STATUS_NO_DEVICE ? "the printer is gone"
                    : st == USB_TRANSFER_STATUS_TIMED_OUT ? "timed out"
                    : st == USB_TRANSFER_STATUS_CANCELED ? "cancelled" : "unknown error";
    char b[LOG_CHARS];
    snprintf(b, sizeof b, "USB: failed after %d of %u bytes: %s", sent, (unsigned)n, why);
    logNote(b);
    if (st == USB_TRANSFER_STATUS_NO_DEVICE || ++tries > 3) { ok = false; break; }
    // A failed transfer leaves the connection halted: reset it, then continue from where it stopped.
    usb_host_endpoint_flush(devHdl, outEp);
    if (usb_host_endpoint_clear(devHdl, outEp) != ESP_OK) { ok = false; logNote("USB: couldn't reset the connection to the printer"); break; }
    data += sent; len -= sent;
    vTaskDelay(pdMS_TO_TICKS(100));
    snprintf(b, sizeof b, "USB: trying again in smaller pieces (attempt %d of 3)", tries);
    logNote(b);
  }
  if (printerReady) printerTrouble = !ok;
  xSemaphoreGive(usbLock);
  return ok;
}

// ---------------------------------------------------------------- raw printing (port 9100)
WiFiServer rawServer(RAW_PRINT_PORT);
static uint8_t netBuf[USB_CHUNK_BYTES];

// ---------------------------------------------------------------- saved fliers
// A flier is a print job saved byte-for-byte in flash (/flierN.bin). Because it's exactly what
// the printer's own driver produced, it reprints correctly on that printer.
bool fsReady = false;

// ---- the saved log. Each log line is appended to /log.txt a few seconds after it happens (from the
// main loop, never from the USB tasks). At 32 KB the file becomes /log-old.txt and a new one starts,
// so the two never take more than 64 KB. At start the last lines are read back into prevLog for the
// page. Batching writes keeps flash wear tiny (a few writes a day on a quiet board).
#define LOG_FILE "/log.txt"
#define LOG_OLD "/log-old.txt"
#define LOG_FILE_MAX 32768
#define PREV_LINES 30
String prevLog;                 // the last lines saved before this start
static uint32_t logSaved = 0;   // logTotal already written to the file
static uint32_t logSavedAt = 0;

void loadPrevLog() {
  if (!fsReady) return;
  File f = FFat.open(LOG_FILE, "r");
  if (!f) return;
  size_t z = f.size(), from = z > 4096 ? z - 4096 : 0;
  f.seek(from);
  String tail = f.readString();
  f.close();
  if (from) { int nl = tail.indexOf('\n'); tail = nl >= 0 ? tail.substring(nl + 1) : String(""); }   // drop the cut-off first line
  int lines = 0, cut = tail.length();
  while (cut > 0) {   // keep the last PREV_LINES lines
    int nl = tail.lastIndexOf('\n', cut - 2);
    if (++lines > PREV_LINES) { tail = tail.substring(cut); break; }
    cut = nl + 1;
    if (nl < 0) break;
  }
  prevLog = tail;
}

// Writes the new log lines to storage. `now` skips the wait (used just before a restart).
void serviceLogFile(bool now = false) {
  if (!fsReady || logSaved == logTotal) return;
  if (!now && millis() - logSavedAt < 5000) return;
  logSavedAt = millis();
  if (FFat.freeBytes() < 65536) { logSaved = logTotal; return; }   // storage nearly full: fliers come first
  File f = FFat.open(LOG_FILE, "a");
  if (!f) return;
  static char line[LOG_CHARS];
  for (;;) {
    uint32_t at = 0; bool more;
    portENTER_CRITICAL(&logMux);
    if (logTotal - logSaved > logCount) logSaved = logTotal - logCount;   // more lines than the memory holds: skip the lost ones
    more = logSaved < logTotal;
    if (more) { uint16_t k = logSaved % LOG_LINES; memcpy(line, logText[k], LOG_CHARS); at = logAt[k]; logSaved++; }
    portEXIT_CRITICAL(&logMux);
    if (!more) break;
    f.print(upTime(at)); f.print("  "); f.println(line);
  }
  bool full = f.size() > LOG_FILE_MAX;
  f.close();
  if (full) { FFat.remove(LOG_OLD); FFat.rename(LOG_FILE, LOG_OLD); }
}

int captureSlot = 0;          // 1..FLIER_COUNT while "save the next print" is armed
uint32_t captureUntil = 0;
String flierName[FLIER_COUNT + 1];
const uint8_t flierPins[] = FLIER_BUTTON_PINS;
static_assert(sizeof(flierPins) == FLIER_COUNT, "FLIER_BUTTON_PINS needs one pin per flier (FLIER_COUNT)");

String flierPath(int n) { return "/flier" + String(n) + ".bin"; }
size_t flierSize(int n) {
  if (!fsReady || !FFat.exists(flierPath(n))) return 0;
  File f = FFat.open(flierPath(n)); size_t z = f.size(); f.close(); return z;
}
String flierPinList() { String s; for (int i = 0; i < FLIER_COUNT; i++) s += (i ? ", " : "") + String(flierPins[i]); return s; }
String flierLabel(int n) { return flierName[n].length() ? flierName[n] : "Flier " + String(n); }

// Printing runs one copy per loop pass, so the page stays responsive and a button press can stop it.
int jobFlier = 0, jobLeft = 0, jobDone = 0;
bool cancelPending = false;             // send the printer's own "cancel jobs" once the current copy is done
// The board hands a whole batch to the printer in a few seconds, but the printer takes far longer to print
// it. Until it has probably finished (about 3 s a copy, at most 3 min), any button press cancels the rest
// instead of starting a new print.
uint32_t drainUntil = 0;
bool batchBusy() { return jobLeft || millis() < drainUntil; }
int flierBatch[FLIER_COUNT + 1];   // copies printed by holding the button

// What each wired button does: 1..FLIER_COUNT = print that flier (the default is its own
// number), or one of the actions below. Set on the bridge's page, kept in settings.
#define ACT_REPRINT 100
#define ACT_STOP    101
#define ACT_LINK    102   // print the text a web address sends back (btnUrl)
#define ACT_PASS    103   // print a random password (made on the board, nothing goes online)
#define ACT_RANDOM  104   // dice, coin flip or a random number
#define ACT_DATE    105   // today's date, with an optional "use by" date
#define ACT_COUNT   106   // a counter: 1, 2, 3 / A, B, C / A1, A2 ... (hold the button to reset)
#define ACT_WIFIQR  107   // a QR code guests scan to join the Wi-Fi
#define ACT_CHECK   108   // asks the order queue right now and prints whether order labels can come through
int btnAct[FLIER_COUNT + 1];
String btnUrl[FLIER_COUNT + 1];
// Settings for the built-in actions, one set per button. Field names double as the page's form names and
// the stored settings' keys (plus the button number): dw3 = button 3's date words, and so on.
struct BtnCfg {
  String words = "Opened", prefix, wname, wpass;
  int days = 0, cnext = 1, cfmt = 0, cper = 10, plen = 16, rmode = 0, rlo = 1, rhi = 100;
};
BtnCfg bcfg[FLIER_COUNT + 1];
String cfgTz = "PST8PDT,M3.2.0,M11.1.0";   // time zone for date stamps
volatile int countResetPending = 0;        // a counter button was held: start it over
// Optional page password (1.32.0). Off unless set. When set, anyone can still open the page and print;
// changes (settings, buttons, fliers, updates) need it once per browser, which then stays unlocked for a year
// by a cookie. Stored as a salted SHA-256, never the password itself. Forgot it: in the first minute after
// plugging the board in, hold BOOT for 15 seconds.
String pwHash, pwSalt, pwToken;
volatile bool pwResetPending = false;
bool cfgBootRows = true;                  // BOOT clicked N times does what row (Button) N does; off: N clicks = Flier N
bool cfgDblReprint = true;                // wired built-in buttons: double-click = the last label again (off: clicks = new copies)
String btnLast[FLIER_COUNT + 1];          // what each built-in / link button printed last (double-click prints it again), until a restart
bool validAct(int a) { return (a >= ACT_REPRINT && a <= ACT_CHECK) || (a >= 1 && a <= FLIER_COUNT); }
bool validUrl(const String &u) { return u.length() < 300 && (u.startsWith("http://") || u.startsWith("https://")); }
volatile int linkPending = 0, linkCopies = 0;   // a button set to "Print from a link" was pressed
#define LINK_TIP "The bridge opens this link when the button is pressed and prints the text it gets back, fitted to the label size set under Label size. Use a page that answers in plain text, for example a weather report, a quote of the day or your own script. Double-click to print the last text again."

void lastBegin() {
  lastRec = false;
  bool wanted = false;
  for (int i = 1; i <= FLIER_COUNT; i++) if (btnAct[i] == ACT_REPRINT) wanted = true;
  if (!wanted) { if (lastJob) { free(lastJob); lastJob = nullptr; lastValid = false; } return; }
  if (!lastJob) lastJob = (uint8_t *)ps_malloc(LAST_JOB_MAX);
  if (!lastJob) return;
  lastFresh = true; lastRec = true;      // the old copy is kept until the new job's first bytes arrive
}
void lastEnd(bool ok) {
  if (lastRec && !lastFresh) lastValid = ok && !lastOver && lastLen > 0;
  lastRec = false;
}

void serviceReprint() {
  if (!reprintPending) return;
  int n = reprintPending; reprintPending = 0;
  if (!lastValid || !lastJob) { logEvent("Nothing to reprint yet (labels are remembered from when a button was set to Reprint, until the board restarts)"); return; }
  int done = 0;
  for (int k = 0; k < n; k++) { if (!printerWrite(lastJob, lastLen)) break; jobsPrinted++; done++; }
  if (done == n) logEvent("Reprinted the last label" + (n > 1 ? String(" x") + String(n) : String("")) + ", " + String(lastLen) + " bytes");
  else logEvent("Reprint FAILED after " + String(done) + " of " + String(n) + " (printer not ready)");
}

void startFlier(int n, int copies) {
  if (n < 1 || n > FLIER_COUNT) return;
  if (!flierSize(n)) { redUntil = millis() + 700; logEvent(flierLabel(n) + " is empty: save a print to it first"); return; }
  if (!printerReady) { logEvent(flierLabel(n) + " FAILED (printer not ready)"); return; }
  jobFlier = n; jobLeft = constrain(copies, 1, 999); jobDone = 0;
}

void stopFlier() {
  if (jobLeft) { logEvent("Stopped " + flierLabel(jobFlier) + " after " + String(jobDone) + " copies"); cancelPending = true; }
  else if (millis() < drainUntil) { logEvent("Stopped: told the printer to drop the copies of " + flierLabel(jobFlier) + " it still had"); cancelPending = true; }
  jobLeft = 0; drainUntil = 0;
}

// ZPL "^MNN" means continuous paper: gap sensing off. On die-cut labels each copy then starts a
// little lower than the one before (top cut off, the next copy's top printed at the bottom). A label
// driver set to "continuous" sends it with every job, and saved fliers keep it. This bridge is for
// labels, so on ZPL printers it is turned into ^MNW (labels with gaps) on the way to the printer.
void fixZplMedia(uint8_t *b, int n, MediaFix &s) {
  if (cfgLang != "zpl") return;
  for (int i = 0; i < n; i++) {
    uint8_t c = b[i];
    if (s.m == 3) { if (c == 'N') { b[i] = 'W'; s.fixed++; } s.m = c == '^' ? 1 : 0; continue; }
    s.m = c == '^' ? 1 : (s.m == 1 && c == 'M') ? 2 : (s.m == 2 && c == 'N') ? 3 : 0;
  }
}

// ---- fliers saved for a printer that speaks the other language (1.37.0, see flier_lang.h)
static bool flInflate(const uint8_t *in, size_t inLen, uint8_t *out, size_t outLen) {
  tinfl_decompressor *inf = (tinfl_decompressor *)malloc(sizeof(tinfl_decompressor));
  if (!inf) return false;
  tinfl_init(inf);
  size_t i = inLen, o = outLen;
  tinfl_status st = tinfl_decompress(inf, in, &i, out, out, &o, TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  free(inf);
  return (st == TINFL_STATUS_DONE || st == TINFL_STATUS_HAS_MORE_OUTPUT) && o == outLen;
}
static uint8_t *flJob = nullptr; static size_t flJobLen = 0;   // the translated flier, kept while its copies print
// At the start of a flier: is it in the language this printer uses? If not, translate it.
// false = it can't be translated (logged); nothing is printed.
static bool flierPrepare(int n) {
  free(flJob); flJob = nullptr; flJobLen = 0;
  if (langAsk || langCheckPending) return true;                 // this printer's language isn't known: don't guess, send it as saved
  File f = FFat.open(flierPath(n)); if (!f) return true;        // the normal path reports it
  size_t len = f.size(); int r = f.read(netBuf, min(len, min(sizeof netBuf, (size_t)1024)));
  FlLang from = r > 0 ? flLang(netBuf, r) : FL_UNKNOWN, to = cfgLang == "tspl" ? FL_TSPL : FL_ZPL;
  if (from == FL_UNKNOWN || from == to) { f.close(); return true; }
  FlConv *c = new FlConv(); uint8_t *in = (uint8_t *)ps_malloc(len + 1);
  bool ok = in && f.seek(0);
  size_t got = 0; while (ok && got < len) { int k = f.read(in + got, min(len - got, (size_t)16384)); if (k <= 0) break; got += k; feedDogs(); }
  f.close();
  String why;
  if (!in || got != len) { ok = false; why = "not enough memory"; }
  if (ok) {
    c->in = in; c->len = len; c->inflate = flInflate; c->to = to;
    ok = from == FL_ZPL ? c->zpl() : c->tspl();
    if (ok) { flJob = c->out.p; flJobLen = c->out.n; c->out.p = nullptr; } else why = c->why.c_str();
  }
  feedDogs();
  free(in); delete c;
  const char *a = from == FL_ZPL ? "ZPL" : "TSPL", *b = to == FL_ZPL ? "ZPL" : "TSPL";
  if (ok) logNote((flierLabel(n) + ": translated from " + a + " to " + b + " for this printer").c_str());
  else {
    logEvent(flierLabel(n) + " NOT printed: saved in " + a + ", this printer uses " + b + ". Load it again from its PDF or picture");
    logNote(("Can't translate it: " + why).c_str());
  }
  return ok;
}

void serviceFlierJob() {
  if (cancelPending && !jobLeft) {
    // ZPL printers (Rongta, Zebra-style) drop anything still queued in their memory on "~JA" (cancel all).
    // Sent only between copies, never inside one: a half-sent label can leave a printer stuck.
    cancelPending = false;
    if (cfgLang == "zpl" && printerReady) printerWrite((const uint8_t *)"~JA\r\n", 5);
  }
  if (!jobLeft) { if (flJob) { free(flJob); flJob = nullptr; } return; }
  if (!jobDone && !flierPrepare(jobFlier)) { jobLeft = 0; redUntil = millis() + 700; return; }
  File f; bool ok = true;
  if (flJob) {                             // translated for this printer
    for (size_t p = 0; ok && p < flJobLen; p += sizeof netBuf) { ok = printerWrite(flJob + p, min(sizeof netBuf, flJobLen - p)); serviceButtons(); }
  } else { f = FFat.open(flierPath(jobFlier)); ok = (bool)f; }
  MediaFix mf;
  while (ok && f) {
    int r = f.read(netBuf, sizeof netBuf);
    if (r <= 0) break;
    fixZplMedia(netBuf, r, mf);
    ok = printerWrite(netBuf, r);
    serviceButtons();                    // a press during the copy is noticed; the copy still finishes whole
  }
  if (f) f.close();
  if (!ok) { logEvent(flierLabel(jobFlier) + " FAILED (printer not ready)"); jobLeft = 0; return; }
  jobsPrinted++; jobDone++;
  if (!jobLeft) return;                  // stopped while this copy was going out (stopFlier logged it)
  jobLeft--;
  if (!jobLeft && jobDone > 1) drainUntil = millis() + min(jobDone * 3000UL, 180000UL);
  if (!jobLeft) logEvent("Printed " + flierLabel(jobFlier) + (jobDone > 1 ? " x " + String(jobDone) : String("")));
}

// Button presses and releases are caught by an interrupt and stamped with their time, then handled
// here. So a click still counts right when it happens while the main loop is busy (checking the
// order queue takes a second or two every 5 seconds). Before 1.23 the keys were only read by the
// loop: a release during a busy moment was missed, and the next press looked like a 2-second hold
// (which prints the whole batch).
#define BTN_KEYS (FLIER_COUNT + 1)   // 0 = the board's BOOT button, 1..FLIER_COUNT = wired buttons
struct BtnEdge { uint8_t k; uint8_t down; uint32_t at; };
static BtnEdge btnQ[64];
static volatile uint16_t btnQHead = 0, btnQTail = 0;
static portMUX_TYPE btnMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t btnPins[BTN_KEYS];

static void btnIsr(void *arg) {
  uint8_t k = (uint8_t)(uintptr_t)arg;
  uint32_t at = (uint32_t)(esp_timer_get_time() / 1000);
  uint8_t down = gpio_get_level((gpio_num_t)btnPins[k]) == 0;
  portENTER_CRITICAL_ISR(&btnMux);
  uint16_t n = (btnQHead + 1) % 64;
  if (n != btnQTail) { btnQ[btnQHead] = {k, down, at}; btnQHead = n; }   // full: dropped (resynced below)
  portEXIT_CRITICAL_ISR(&btnMux);
}

void startButtons() {
  btnPins[0] = 0;
  for (int k = 1; k < BTN_KEYS; k++) btnPins[k] = flierPins[k - 1];
  for (int k = 0; k < BTN_KEYS; k++) { pinMode(btnPins[k], INPUT_PULLUP); attachInterruptArg(btnPins[k], btnIsr, (void *)(uintptr_t)k, CHANGE); }
}

void serviceButtons() {
  static bool isDown[BTN_KEYS] = {}, held[BTN_KEYS] = {};
  static uint32_t downAt[BTN_KEYS] = {}, upAt[BTN_KEYS] = {}, lastEdge[BTN_KEYS] = {};
  static int clicks[BTN_KEYS] = {};
  static uint32_t lastAction = 0;
  // Wired buttons (1..7) each do what they're set to on the page (btnAct): by default button N prints
  // flier N, and its clicks say how many: click 3 times = 3 copies (up to MAX_CLICKS). Hold 2 s = that
  // flier's batch. Press while printing = stop.
  // The BOOT button (0) is different: 1 to FLIER_COUNT quick clicks pick the flier (more count as the
  // last one), holding on the last click prints that flier's batch, any press while printing stops.
  auto act = [&](int k, bool hold, int count) {
    int a = btnAct[k];
    if (a == ACT_STOP) stopFlier();
    else if (a == ACT_REPRINT) reprintPending = min(reprintPending + count, MAX_CLICKS);
    else if (a == ACT_COUNT && hold) countResetPending = k;                        // hold a counter button = start over
    else if (a >= ACT_LINK) { if (!linkPending) { linkPending = k; linkCopies = constrain(count, 1, MAX_CLICKS); } }
    else startFlier(a, hold ? flierBatch[constrain(a, 1, FLIER_COUNT)] : count);
  };
  auto finished = [&](int k) {   // clicking stopped for 600 ms
    lastAction = millis();
    if (k) act(k, false, clicks[k]);
    else { int n = min(clicks[0], FLIER_COUNT); if (cfgBootRows) act(n, false, 1); else startFlier(n, 1); }
    clicks[k] = 0;
  };
  auto hold = [&](int k) {       // held 2 s
    held[k] = true; lastAction = millis();
    if (k) { clicks[k] = 0; act(k, true, 1); }
    else { int n = min(clicks[0] + 1, FLIER_COUNT); clicks[0] = 0; if (cfgBootRows) act(n, true, 1); else startFlier(n, flierBatch[n]); }
  };
  auto edge = [&](int k, bool down, uint32_t at) {
    if (down == isDown[k]) return;
    if (!isDown[k] && clicks[k] && (int32_t)(at - upAt[k]) > 600) finished(k);   // that clicking ended before this press
    isDown[k] = down; lastEdge[k] = at;
    if (down) {
      downAt[k] = at; held[k] = false;
      if (k) { char b[48]; snprintf(b, sizeof b, "Key %d pressed (GPIO %d)", k, btnPins[k]); logNote(b); }
      if (batchBusy() && (k == 0 || millis() - lastAction > 500)) { stopFlier(); held[k] = true; clicks[k] = 0; lastAction = millis(); }   // any press stops a batch
    } else if (!held[k]) {
      uint32_t len = at - downAt[k];
      if (len > 2000) hold(k);                       // a real 2 s hold that happened while the loop was busy
      else if (len > 30) { if (clicks[k] < MAX_CLICKS) clicks[k]++; upAt[k] = at; blinkUntil = millis() + 120; }
    }
  };
  for (;;) {
    BtnEdge e; bool got = false;
    portENTER_CRITICAL(&btnMux);
    if (btnQTail != btnQHead) { e = btnQ[btnQTail]; btnQTail = (btnQTail + 1) % 64; got = true; }
    portEXIT_CRITICAL(&btnMux);
    if (!got) break;
    if (e.k >= BTN_KEYS) continue;
    if (e.down != isDown[e.k] && e.at - lastEdge[e.k] < 20) continue;   // contact bounce: settled below
    edge(e.k, e.down, e.at);
  }
  uint32_t now = millis();
  for (int k = 0; k < BTN_KEYS; k++) {
    bool phys = digitalRead(btnPins[k]) == LOW;
    if (phys != isDown[k] && now - lastEdge[k] >= 20) edge(k, phys, now);   // settle bounce or a dropped edge
    if (k == 0 && isDown[0] && !held[0] && downAt[0] < 60000) {   // first minute after power-up: a 15 s BOOT hold clears the page password
      if (now - downAt[0] > 15000) { held[0] = true; clicks[0] = 0; pwResetPending = true; }
      continue;                                                   // shorter holds act when released (below), not at 2 s
    }
    if (isDown[k] && !held[k] && now - downAt[k] > 2000) hold(k);
    else if (!isDown[k] && clicks[k] && (int32_t)(now - upAt[k]) > 600) finished(k);
  }
}

extern bool setupMode;
extern float cfgVoiceW, cfgVoiceH; extern bool cfgVoiceFlip;   // the shared Label size (voice labels and text buttons)
extern bool earListening, earSeen, earPaired;   // voice labels: an ear board's key is held / one has talked / at least one is paired
String earSummary();                            // the paired ear boards' nicknames ("Kitchen ear, Red top ear"), empty = none named
bool earActive();
void updateLed() {
  const uint8_t L = LED_BRIGHTNESS;
  if (millis() < blinkUntil) ledSet(L, L, L);                      // white flash: a button click was counted
  else if (millis() < redUntil) ledSet(L, 0, 0);                   // red flash: that flier slot is empty
  else if (millis() < greenUntil) ledSet(0, L, 0);                 // green flash: a counter button was held, it starts over
  else if (earListening) ledSet(L, L, L);                          // white: the ear board is listening
  else if (booting) ledSet(0, L / 2, L / 2);                       // cyan: starting up
  else if (setupMode) ledSet(L / 2, 0, L);                         // purple: setup mode
  else if (!printerReady || printerTrouble) ledSet(L, 0, 0);       // red: no printer, or it stopped responding
  else if (batchBusy()) ledSet(0, 0, L);                           // blue: printing (any button stops it)
  else if (captureSlot && millis() < captureUntil) ledSet(L, L * 2 / 3, 0);  // yellow: waiting to save a flier
  else ledSet(0, L * 2 / 3, 0);                                    // green: ready
}

void serviceRawPrinting() {
  WiFiClient c = rawServer.accept();
  if (!c) return;
  if (captureSlot && millis() > captureUntil) { captureSlot = 0; logEvent("Stopped waiting to save a flier"); }
  int slot = captureSlot;
  File out;
  if (slot) out = FFat.open("/capture.tmp", FILE_WRITE);
  size_t total = 0; bool ok = true;
  uint32_t lastData = millis();
  MediaFix mf;
  if (!slot) lastBegin();
  while (c.connected() || c.available()) {
    int n = c.read(netBuf, sizeof netBuf);
    if (n > 0) {
      lastData = millis();
      fixZplMedia(netBuf, n, mf);
      if (slot) { if (ok && out.write(netBuf, n) != (size_t)n) ok = false; }
      else if (ok && !printerWrite(netBuf, n)) ok = false;
      total += n;
    } else {
      if (millis() - lastData > 15000) break;  // sender went quiet
      delay(2);
    }
  }
  c.stop();
  lastEnd(ok && total);
  if (mf.fixed) logNote("Changed continuous paper (^MNN) to labels with gaps in that job, so copies don't creep down");
  if (slot) {
    out.close();
    if (!total) return;  // just a connection check, keep waiting
    captureSlot = 0;
    if (ok) {
      FFat.remove(flierPath(slot));
      FFat.rename("/capture.tmp", flierPath(slot));
      logEvent("Saved " + flierLabel(slot) + " (" + String(total / 1024 + 1) + " KB). Press its button to print.");
    } else {
      FFat.remove("/capture.tmp");
      logEvent("Couldn't save " + flierLabel(slot) + ": storage full?");
    }
    return;
  }
  if (total) {
    if (ok) jobsPrinted++;
    logEvent(String(ok ? "Printed network job, " : "Network job FAILED (printer not ready), ") + total + " bytes");
  }
}

// ---------------------------------------------------------------- print queue (HTTPS)
// GET  <QUEUE_URL>/next  -> 204 when empty, or 200 with raw printer bytes and header X-Job-Id
// POST <QUEUE_URL>/ack?id=<id>  after a job prints
uint32_t lastPoll = 0;
// Jobs printed recently. The queue's storage can keep saying "not done yet" for up to a
// minute after we confirm a job, so the same job may be offered again: never print it twice.
String recentJobs[16]; uint8_t recentNext = 0;
// The last label picture received, kept so it can be checked at /lastlabel.png if a print looks wrong.
uint8_t *lastPng = nullptr; size_t lastPngLen = 0;
static bool printedBefore(const String &id) { for (auto &j : recentJobs) if (j.length() && j == id) return true; return false; }

// ---------------------------------------------------------------- picture labels
// Queue jobs that are PNG pictures (e.g. Shippo shipping labels) are decoded here and sent to
// the printer as a 4x6 dot image in its own language, so every barcode prints exactly as drawn,
// even on printers that only understand part of ZPL. Optional text (X-Label-Text header, e.g.
// "2x G3") is added on top. The PNG is decoded one row at a time, so even large labels fit.

// (PngDec, the decoder state, lives in png_label.h so Arduino's auto-generated prototypes can see it.)

static inline bool pngDark(const PngDec &d, const uint8_t *row, uint32_t x) {
  if (d.depth < 8) {
    uint32_t bit = x * d.depth; uint8_t v = (row[bit >> 3] >> (8 - d.depth - (bit & 7))) & ((1 << d.depth) - 1);
    return d.ctype == 3 ? d.palDark[v] : v < (1 << (d.depth - 1));
  }
  const uint8_t *px = row + x * d.ch;
  switch (d.ctype) {
    case 0: return px[0] < 128;
    case 3: return d.palDark[px[0]];
    case 4: return px[1] >= 128 && px[0] < 128;
    case 6: if (px[3] < 128) return false;  // transparent = white
    default: return ((px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8) < 128;
  }
}

static inline void dotOn(PngDec &d, int x, int y) { d.out[y * LBL_ROWB + (x >> 3)] |= 0x80 >> (x & 7); }

// A full source row is ready: copy it into every output row/column that samples it.
static void pngRowDone(PngDec &d, const uint8_t *row) {
  uint32_t y = d.y;
  if (!d.rot) {
    while (d.p0 < d.th && d.sy0[d.p0] < (int)y) d.p0++;
    for (int t = d.p0; t < d.th && d.sy0[t] == (int)y; t++)
      for (int tx = 0; tx < d.tw; tx++) if (pngDark(d, row, d.sx0[tx])) dotOn(d, d.ox + tx, d.oy + t);
    while (d.p1 < d.th && d.sy1[d.p1] < (int)y) d.p1++;
    for (int t = d.p1; t < d.th && d.sy1[t] == (int)y; t++)
      for (int tx = 0; tx < d.tw; tx++) if (pngDark(d, row, d.sx1[tx])) dotOn(d, d.ox + tx, d.oy + t);
  } else {  // landscape picture: source rows become output columns (turned 90 degrees)
    while (d.p0 < d.tw && d.sx0[d.p0] < (int)y) d.p0++;
    for (int t = d.p0; t < d.tw && d.sx0[t] == (int)y; t++)
      for (int ty = 0; ty < d.th; ty++) if (pngDark(d, row, d.w - 1 - d.sy0[ty])) dotOn(d, d.ox + t, d.oy + ty);
    while (d.p1 < d.tw && d.sx1[d.p1] < (int)y) d.p1++;
    for (int t = d.p1; t < d.tw && d.sx1[t] == (int)y; t++)
      for (int ty = 0; ty < d.th; ty++) if (pngDark(d, row, d.w - 1 - d.sy1[ty])) dotOn(d, d.ox + t, d.oy + ty);
  }
}

static void pngFeed(PngDec &d, const uint8_t *data, size_t n) {
  while (n && d.y < d.h) {
    size_t take = min((size_t)(d.stride + 1 - d.fill), n);
    memcpy(d.cur + d.fill, data, take); d.fill += take; data += take; n -= take;
    if (d.fill < d.stride + 1) break;
    uint8_t f = d.cur[0], *r = d.cur + 1, *pr = d.prev + 1;
    for (uint32_t x = 0; x < d.stride; x++) {
      int a = x >= d.bpp ? r[x - d.bpp] : 0, up = d.y ? pr[x] : 0, c = (d.y && x >= d.bpp) ? pr[x - d.bpp] : 0;
      if (f == 1) r[x] += a; else if (f == 2) r[x] += up; else if (f == 3) r[x] += (a + up) >> 1;
      else if (f == 4) { int p = a + up - c, pa = abs(p - a), pb = abs(p - up), pc = abs(p - c); r[x] += (pa <= pb && pa <= pc) ? a : (pb <= pc ? up : c); }
    }
    pngRowDone(d, r);
    uint8_t *t = d.prev; d.prev = d.cur; d.cur = t;
    d.fill = 0; d.y++;
  }
}

static void freePng(PngDec &d) {
  free(d.cur); free(d.prev); free(d.sx0); free(d.sx1); free(d.sy0); free(d.sy1); free(d.out);
}

// Builds the 1-bit label image from PNG bytes. Returns an error message, or "" on success.
static String decodePngLabel(const uint8_t *png, size_t len, PngDec &d) {
  static const uint8_t SIG[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  if (len < 33 || memcmp(png, SIG, 8)) return "not a PNG";
  auto be32 = [&](size_t i) { return (uint32_t)png[i] << 24 | png[i + 1] << 16 | png[i + 2] << 8 | png[i + 3]; };
  // Gather IHDR, PLTE and all IDAT data.
  size_t p = 8, idatLen = 0; const uint8_t *pal = nullptr; size_t palLen = 0; uint8_t inter = 0;
  for (size_t q = 8; q + 8 <= len; ) {
    uint32_t n = be32(q); if (q + 12 + n > len) break;
    if (!memcmp(png + q + 4, "IDAT", 4)) idatLen += n;
    q += 12 + n;
  }
  uint8_t *idat = (uint8_t *)ps_malloc(idatLen ? idatLen : 1); if (!idat) return "out of memory";
  size_t ip = 0;
  while (p + 8 <= len) {
    uint32_t n = be32(p); const uint8_t *t = png + p + 4, *dd = png + p + 8; if (p + 12 + n > len) break;
    if (!memcmp(t, "IHDR", 4)) { d.w = be32(p + 8); d.h = be32(p + 12); d.depth = dd[8]; d.ctype = dd[9]; inter = dd[12]; }
    else if (!memcmp(t, "PLTE", 4)) { pal = dd; palLen = n; }
    else if (!memcmp(t, "IDAT", 4)) { memcpy(idat + ip, dd, n); ip += n; }
    else if (!memcmp(t, "IEND", 4)) break;
    p += 12 + n;
  }
  const uint8_t chans[7] = {1, 0, 3, 1, 2, 0, 4};
  d.ch = d.ctype <= 6 ? chans[d.ctype] : 0;
  if (!d.w || !d.h || !d.ch || inter || d.depth > 8 || d.w > 4000 || d.h > 6000) { free(idat); return "unsupported PNG"; }
  for (size_t i = 0; i < palLen / 3; i++) d.palDark[i] = ((pal[i * 3] * 77 + pal[i * 3 + 1] * 150 + pal[i * 3 + 2] * 29) >> 8) < 128;
  d.stride = (d.w * d.ch * d.depth + 7) / 8; d.bpp = max(1, (d.ch * d.depth) / 8);
  d.cur = (uint8_t *)ps_calloc(d.stride + 1, 1); d.prev = (uint8_t *)ps_calloc(d.stride + 1, 1);
  d.out = (uint8_t *)ps_calloc(LBL_ROWB * LBL_H, 1);
  // Fit the picture into 4x6, turning landscape pictures upright. Each dot samples two nearby
  // source pixels so thin barcode bars survive shrinking (Shippo pictures are higher resolution).
  d.rot = d.w > d.h;
  int sw = d.rot ? d.h : d.w, sh = d.rot ? d.w : d.h;
  d.sc = min((float)LBL_W / sw, (float)LBL_H / sh);
  d.tw = min(LBL_W, (int)lroundf(sw * d.sc)); d.th = min(LBL_H, (int)lroundf(sh * d.sc));
  d.ox = (LBL_W - d.tw) / 2; d.oy = (LBL_H - d.th) / 2;
  d.sx0 = (int16_t *)malloc(d.tw * 2); d.sx1 = (int16_t *)malloc(d.tw * 2);
  d.sy0 = (int16_t *)malloc(d.th * 2); d.sy1 = (int16_t *)malloc(d.th * 2);
  if (!d.cur || !d.prev || !d.out || !d.sx0 || !d.sx1 || !d.sy0 || !d.sy1) { free(idat); return "out of memory"; }
  for (int i = 0; i < d.tw; i++) { d.sx0[i] = min(sw - 1, (int)(i / d.sc)); d.sx1[i] = min(sw - 1, (int)((i + 0.5f) / d.sc)); }
  for (int i = 0; i < d.th; i++) { d.sy0[i] = min(sh - 1, (int)(i / d.sc)); d.sy1[i] = min(sh - 1, (int)((i + 0.5f) / d.sc)); }
  // Inflate with the chip's built-in decompressor, using a 32 KB circular window.
  tinfl_decompressor *inf = (tinfl_decompressor *)malloc(sizeof(tinfl_decompressor));
  uint8_t *win = (uint8_t *)ps_malloc(TINFL_LZ_DICT_SIZE);
  if (!inf || !win) { free(inf); free(win); free(idat); return "out of memory"; }
  tinfl_init(inf);
  size_t inPos = 0, winPos = 0; tinfl_status st;
  do {
    size_t inBytes = idatLen - inPos, outBytes = TINFL_LZ_DICT_SIZE - winPos;
    st = tinfl_decompress(inf, idat + inPos, &inBytes, win, win + winPos, &outBytes, TINFL_FLAG_PARSE_ZLIB_HEADER);
    inPos += inBytes;
    pngFeed(d, win + winPos, outBytes);
    winPos = (winPos + outBytes) & (TINFL_LZ_DICT_SIZE - 1);
  } while (st == TINFL_STATUS_HAS_MORE_OUTPUT);
  free(inf); free(win); free(idat);
  if (st != TINFL_STATUS_DONE || d.y < d.h) return "couldn't decompress the PNG";
  return "";
}

// A small built-in font (5x7 dots per letter, scaled up) so the bridge can draw text into a
// picture. Some TSPL printers (Rollo, for one) only accept pictures: TSPL's TEXT, BOX and BARCODE
// commands print nothing on them and leave the printer stuck until it's turned off and on.
static const uint8_t FONT5X7[] PROGMEM = {
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x5F,0x00,0x00,0x00,0x07,0x00,0x07,0x00,0x14,0x7F,0x14,0x7F,0x14,
  0x24,0x2A,0x7F,0x2A,0x12,0x23,0x13,0x08,0x64,0x62,0x36,0x49,0x55,0x22,0x50,0x00,0x05,0x03,0x00,0x00,
  0x00,0x1C,0x22,0x41,0x00,0x00,0x41,0x22,0x1C,0x00,0x14,0x08,0x3E,0x08,0x14,0x08,0x08,0x3E,0x08,0x08,
  0x00,0x50,0x30,0x00,0x00,0x08,0x08,0x08,0x08,0x08,0x00,0x60,0x60,0x00,0x00,0x20,0x10,0x08,0x04,0x02,
  0x3E,0x51,0x49,0x45,0x3E,0x00,0x42,0x7F,0x40,0x00,0x42,0x61,0x51,0x49,0x46,0x21,0x41,0x45,0x4B,0x31,
  0x18,0x14,0x12,0x7F,0x10,0x27,0x45,0x45,0x45,0x39,0x3C,0x4A,0x49,0x49,0x30,0x01,0x71,0x09,0x05,0x03,
  0x36,0x49,0x49,0x49,0x36,0x06,0x49,0x49,0x29,0x1E,0x00,0x36,0x36,0x00,0x00,0x00,0x56,0x36,0x00,0x00,
  0x08,0x14,0x22,0x41,0x00,0x14,0x14,0x14,0x14,0x14,0x00,0x41,0x22,0x14,0x08,0x02,0x01,0x51,0x09,0x06,
  0x32,0x49,0x79,0x41,0x3E,0x7E,0x11,0x11,0x11,0x7E,0x7F,0x49,0x49,0x49,0x36,0x3E,0x41,0x41,0x41,0x22,
  0x7F,0x41,0x41,0x22,0x1C,0x7F,0x49,0x49,0x49,0x41,0x7F,0x09,0x09,0x09,0x01,0x3E,0x41,0x49,0x49,0x7A,
  0x7F,0x08,0x08,0x08,0x7F,0x00,0x41,0x7F,0x41,0x00,0x20,0x40,0x41,0x3F,0x01,0x7F,0x08,0x14,0x22,0x41,
  0x7F,0x40,0x40,0x40,0x40,0x7F,0x02,0x0C,0x02,0x7F,0x7F,0x04,0x08,0x10,0x7F,0x3E,0x41,0x41,0x41,0x3E,
  0x7F,0x09,0x09,0x09,0x06,0x3E,0x41,0x51,0x21,0x5E,0x7F,0x09,0x19,0x29,0x46,0x46,0x49,0x49,0x49,0x31,
  0x01,0x01,0x7F,0x01,0x01,0x3F,0x40,0x40,0x40,0x3F,0x1F,0x20,0x40,0x20,0x1F,0x3F,0x40,0x38,0x40,0x3F,
  0x63,0x14,0x08,0x14,0x63,0x07,0x08,0x70,0x08,0x07,0x61,0x51,0x49,0x45,0x43,0x00,0x7F,0x41,0x41,0x00,
  0x02,0x04,0x08,0x10,0x20,0x00,0x41,0x41,0x7F,0x00,0x04,0x02,0x01,0x02,0x04,0x40,0x40,0x40,0x40,0x40,
  0x00,0x01,0x02,0x04,0x00,0x20,0x54,0x54,0x54,0x78,0x7F,0x48,0x44,0x44,0x38,0x38,0x44,0x44,0x44,0x20,
  0x38,0x44,0x44,0x48,0x7F,0x38,0x54,0x54,0x54,0x18,0x08,0x7E,0x09,0x01,0x02,0x0C,0x52,0x52,0x52,0x3E,
  0x7F,0x08,0x04,0x04,0x78,0x00,0x44,0x7D,0x40,0x00,0x20,0x40,0x44,0x3D,0x00,0x7F,0x10,0x28,0x44,0x00,
  0x00,0x41,0x7F,0x40,0x00,0x7C,0x04,0x18,0x04,0x78,0x7C,0x08,0x04,0x04,0x78,0x38,0x44,0x44,0x44,0x38,
  0x7C,0x14,0x14,0x14,0x08,0x08,0x14,0x14,0x18,0x7C,0x7C,0x08,0x04,0x04,0x08,0x48,0x54,0x54,0x54,0x20,
  0x04,0x3F,0x44,0x40,0x20,0x3C,0x40,0x40,0x20,0x7C,0x1C,0x20,0x40,0x20,0x1C,0x3C,0x40,0x30,0x40,0x3C,
  0x44,0x28,0x10,0x28,0x44,0x0C,0x50,0x50,0x50,0x3C,0x44,0x64,0x54,0x4C,0x44,0x00,0x08,0x36,0x41,0x00,
  0x00,0x00,0x7F,0x00,0x00,0x00,0x41,0x36,0x08,0x00,0x08,0x04,0x08,0x10,0x08
};
// Draws s into a 1-bit picture (1 = black, rowb bytes per row), each font dot sc x sc pixels.
static void drawText(uint8_t *bm, int rowb, int W, int H, int x, int y, const String &s, int sc) {
  for (size_t i = 0; i < s.length(); i++, x += 6 * sc) {
    uint8_t ch = (uint8_t)s[i];
    if (ch < 32 || ch > 126) ch = '?';
    for (int c = 0; c < 5; c++) {
      uint8_t col = pgm_read_byte(&FONT5X7[(ch - 32) * 5 + c]);
      for (int r = 0; r < 7; r++) {
        if (!(col >> r & 1)) continue;
        for (int yy = y + r * sc; yy < y + (r + 1) * sc; yy++)
          for (int xx = x + c * sc; xx < x + (c + 1) * sc; xx++)
            if (xx >= 0 && yy >= 0 && xx < W && yy < H) bm[yy * rowb + (xx >> 3)] |= 0x80 >> (xx & 7);
      }
    }
  }
}

// ---- smooth text (1.33.0): the label font drawn at any size, edges cut at half grey for a thermal printer
static stbtt_fontinfo labelFontInfo;
static bool labelFontOk() {
  static int ok = -1;
  if (ok < 0) ok = stbtt_InitFont(&labelFontInfo, LABEL_FONT, stbtt_GetFontOffsetForIndex(LABEL_FONT, 0)) ? 1 : 0;
  return ok == 1;
}
// Width in pixels of s at this scale (characters the font lacks count as "?").
static int smoothWidth(const String &s, float scale) {
  float w = 0;
  for (size_t i = 0; i < s.length(); i++) {
    int c = (uint8_t)s[i]; if (c < 32 || c > 126) c = '?';
    int adv, lsb; stbtt_GetCodepointHMetrics(&labelFontInfo, c, &adv, &lsb);
    w += adv * scale;
  }
  return (int)ceilf(w);
}
// Draws s with its baseline at y, starting at x, into a 1-bit picture (1 = black, rowb bytes per row).
static void drawSmooth(uint8_t *bm, int rowb, int W, int H, float x, int y, const String &s, float scale) {
  for (size_t i = 0; i < s.length(); i++) {
    int c = (uint8_t)s[i]; if (c < 32 || c > 126) c = '?';
    int adv, lsb; stbtt_GetCodepointHMetrics(&labelFontInfo, c, &adv, &lsb);
    int x0, y0, x1, y1; float sx = x - floorf(x);
    stbtt_GetCodepointBitmapBoxSubpixel(&labelFontInfo, c, scale, scale, sx, 0, &x0, &y0, &x1, &y1);
    int gw = x1 - x0, gh = y1 - y0;
    if (gw > 0 && gh > 0) {
      uint8_t *g = (uint8_t *)ps_malloc(gw * gh);
      if (g) {
        stbtt_MakeCodepointBitmapSubpixel(&labelFontInfo, g, gw, gh, gw, scale, scale, sx, 0, c);
        int ox = (int)floorf(x) + x0, oy = y + y0;
        for (int yy = 0; yy < gh; yy++) {
          int py = oy + yy; if (py < 0 || py >= H) continue;
          for (int xx = 0; xx < gw; xx++) {
            int px = ox + xx; if (px < 0 || px >= W || g[yy * gw + xx] < 128) continue;
            bm[py * rowb + (px >> 3)] |= 0x80 >> (px & 7);
          }
        }
        free(g);
      }
    }
    x += adv * scale;
  }
}

// Sends the decoded label to the printer in ZPL or TSPL, with the optional text on top.
// "note" (lines split by "|") is printed big down the label, e.g. a heads-up slip for an order
// whose label wasn't bought.
static bool printLabelImage(const PngDec &d, String text, String note) {
  note.replace("^", ""); note.replace("~", ""); note.replace("\"", "'"); note = note.substring(0, 160);
  String noteLines[8]; int nLines = 0;
  for (int a = 0; note.length() && a <= (int)note.length() && nLines < 8; ) {
    int b = note.indexOf('|', a); if (b < 0) b = note.length();
    noteLines[nLines++] = note.substring(a, b); a = b + 1;
  }
  text.replace("^", ""); text.replace("~", ""); text.replace("\"", "'"); text = text.substring(0, 40);
  static char buf[4096]; size_t n = 0;
  auto flush = [&]() { bool ok = !n || printerWrite((const uint8_t *)buf, n); n = 0; return ok; };
  auto put = [&](const char *s, size_t l) { while (l) { size_t k = min(l, sizeof buf - n); memcpy(buf + n, s, k); n += k; s += k; l -= k; if (n == sizeof buf && !flush()) return false; } return true; };
  auto puts_ = [&](const String &s) { return put(s.c_str(), s.length()); };
  // The picture is sent in bands of rows, skipping blank ones, with a short pause after each.
  // One big image can overrun a cheap printer's input buffer: lost bytes shift the rest of the
  // label sideways. Small bands keep each piece easy to digest and limit any damage to one band.
  const int BAND = 32;
  auto blank = [&](int y0, int rows) { for (int i = y0 * LBL_ROWB, e = (y0 + rows) * LBL_ROWB; i < e; i++) if (d.out[i]) return false; return true; };
  if (cfgLang == "tspl") {
    // The text goes into the picture itself (see drawText): right-aligned in the same 360-dot box
    // ZPL uses for the item code, on up to two lines, and the note lines big down the label.
    if (text.length()) {
      int sc = text.length() <= 8 ? 7 : text.length() <= 24 ? 5 : 3, per = 360 / (6 * sc);
      for (int ln = 0; ln < 2 && ln * per < (int)text.length(); ln++) {
        String part = text.substring(ln * per, (ln + 1) * per);
        drawText(d.out, LBL_ROWB, LBL_W, LBL_H, 790 - (int)part.length() * 6 * sc, 412 + ln * 9 * sc, part, sc);
      }
    }
    for (int i = 0; i < nLines; i++) {
      int sc = min(i < 2 ? 12 : 9, (LBL_W - 60) / (6 * max(1, (int)noteLines[i].length())));
      drawText(d.out, LBL_ROWB, LBL_W, LBL_H, 30, 160 + i * 120, noteLines[i], max(sc, 2));
    }
    if (!puts_("SIZE 101.6 mm,152.4 mm\r\nGAP 3 mm,0 mm\r\nDIRECTION 0\r\nCLS\r\n")) return false;
    for (int y0 = 0; y0 < LBL_H; y0 += BAND) {
      int rows = min(BAND, LBL_H - y0);
      if (blank(y0, rows)) continue;
      if (!puts_("BITMAP 0," + String(y0) + "," + String(LBL_ROWB) + "," + String(rows) + ",0,")) return false;
      for (int i = y0 * LBL_ROWB, e = (y0 + rows) * LBL_ROWB; i < e; i++) { char c = (char)(~d.out[i]); if (!put(&c, 1)) return false; }  // TSPL: 0 = black
      if (!puts_("\r\n") || !flush()) return false;
      delay(15);
    }
    return puts_("PRINT 1,1\r\n") && flush();
  }
  // Set the printer up first, the way a Windows label driver does before every job: label with
  // gaps (^MNW), its width and length, normal backfeed, no offsets. Without this the label
  // inherits whatever the last job left behind. A driver set to "continuous" media (^MNN) turns
  // gap sensing off, and order labels then start wherever the paper happens to be: top cut off.
  if (!puts_("^XA^SZ2^JMA^MCY^PMN^PW" + String(LBL_W) + "^MNW^LL" + String(LBL_H) + "~JSN^JZY^LH0,0^LRN^XZ")) return false;
  if (!puts_("^XA^PW" + String(LBL_W) + "^LL" + String(LBL_H) + "^LH0,0")) return false;
  static const char HX[] = "0123456789ABCDEF";
  for (int y0 = 0; y0 < LBL_H; y0 += BAND) {
    int rows = min(BAND, LBL_H - y0), bytes = rows * LBL_ROWB;
    if (blank(y0, rows)) continue;
    if (!puts_("^FO0," + String(y0) + "^GFA," + String(bytes) + "," + String(bytes) + "," + String(LBL_ROWB) + ",")) return false;
    for (int i = y0 * LBL_ROWB, e = (y0 + rows) * LBL_ROWB; i < e; i++) { char h2[2] = {HX[d.out[i] >> 4], HX[d.out[i] & 15]}; if (!put(h2, 2)) return false; }
    if (!puts_("^FS") || !flush()) return false;
    delay(15);
  }
  String tail = "";
  if (text.length()) tail += "^FO430,412^A0N,64,64^FB360,2,0,R^FD" + text + "^FS";
  for (int i = 0; i < nLines; i++) tail += "^FO30," + String(160 + i * 120) + "^A0N," + String(i < 2 ? 96 : 72) + "," + String(i < 2 ? 96 : 72) + "^FD" + noteLines[i] + "^FS";
  tail += "^XZ";
  return puts_(tail) && flush();
}

static bool isPng(const uint8_t *b, size_t n) { return n > 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G'; }

uint32_t queueFailSince = 0;  // when queued orders started failing to print (0 = printing fine)
bool queueDown = false;  // the order queue couldn't be reached on the last try
void pollQueue() {
  if (cfgQueueUrl.isEmpty() || !printerReady || WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastPoll < QUEUE_POLL_SECONDS * 1000UL) return;
  lastPoll = millis();

  WiFiClientSecure tls;
  tls.setInsecure();  // jobs are authenticated by the token; see README for pinning a CA
  HTTPClient http;
  const char *hdrs[] = {"X-Job-Id", "X-Label-Text", "X-Label-Note"};
  if (!http.begin(tls, cfgQueueUrl + "/next")) return;
  http.collectHeaders(hdrs, 3);
  http.addHeader("X-Bridge-Accepts", "image/png");
  http.addHeader("X-Bridge-Page", "http://" + WiFi.localIP().toString() + "/");  // lets the queue's settings page link back here
  http.addHeader("Authorization", "Bearer " + cfgQueueToken);
  int code = http.GET();
  if (code <= 0) { if (!queueDown) { queueDown = true; logNote(("Queue: couldn't reach the server (" + String(code) + ")").c_str()); } }
  else if (queueDown) { queueDown = false; logNote("Queue: server reachable again"); }
  if (code != 200) { http.end(); if (code != 204 && code > 0) logEvent("Queue: HTTP " + String(code)); return; }

  String id = http.header("X-Job-Id"), labelText = http.header("X-Label-Text"), labelNote = http.header("X-Label-Note");
  bool repeat = id.length() && printedBefore(id);
  if (repeat) http.end();
  else {
  int size = http.getSize();
  if (size <= 0 || size > MAX_JOB_BYTES) { http.end(); logEvent("Queue: job size not supported"); return; }
  uint8_t *job = (uint8_t *)ps_malloc(size);
  if (!job) { http.end(); logEvent("Queue: out of memory"); return; }
  WiFiClient *s = http.getStreamPtr();
  int got = 0; uint32_t t0 = millis();
  while (got < size && millis() - t0 < 20000) {
    int n = s->read(job + got, size - got);
    if (n > 0) got += n; else delay(5);
  }
  http.end();
  bool ok = false;
  lastBegin();
  if (got == size && isPng(job, size)) {
    PngDec d;
    String err = decodePngLabel(job, size, d);
    if (err.length()) logEvent("Queue: label picture " + id + ": " + err);
    else ok = printLabelImage(d, labelText, labelNote);
    freePng(d);
    free(lastPng); lastPng = job; lastPngLen = size; job = nullptr;
  } else {
    ok = (got == size) && printerWrite(job, size);
  }
  free(job);
  lastEnd(ok);
  if (!ok) { if (!queueFailSince) queueFailSince = millis() | 1; logEvent("Queue: job " + id + " FAILED, will retry"); return; }
  queueFailSince = 0;
  jobsPrinted++;
  logEvent("Printed queued job " + id);
  if (id.length()) { recentJobs[recentNext] = id; recentNext = (recentNext + 1) % 16; }
  }

  HTTPClient ack;
  WiFiClientSecure tls2; tls2.setInsecure();
  if (ack.begin(tls2, cfgQueueUrl + "/ack?id=" + id)) {
    ack.addHeader("Authorization", "Bearer " + cfgQueueToken);
    ack.POST("");
    ack.end();
  }
}

// ---------------------------------------------------------------- web page
WebServer web(80);
DNSServer dns;
bool setupMode = false;
bool setupFromFail = false;  // setup mode only because the saved Wi-Fi didn't answer (router off?)
uint32_t setupSince = 0;

String htmlEsc(const String &s) {
  String o; for (char ch : s) { if (ch == '<') o += "&lt;"; else if (ch == '>') o += "&gt;"; else if (ch == '"') o += "&quot;"; else if (ch == '&') o += "&amp;"; else o += ch; }
  return o;
}

const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>BTL Print Bridge</title><link rel="icon" type="image/svg+xml" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'%3E%3Crect width='64' height='64' rx='14' fill='%2315171d'/%3E%3Crect x='17' y='15' width='30' height='40' rx='4' fill='%23ffbf1f'/%3E%3Crect x='23' y='24' width='18' height='4' rx='2' fill='%2315171d'/%3E%3Crect x='23' y='32' width='18' height='4' rx='2' fill='%2315171d'/%3E%3Crect x='23' y='40' width='11' height='4' rx='2' fill='%2315171d'/%3E%3Crect x='8' y='9' width='48' height='10' rx='5' fill='%239aa2ae'/%3E%3Crect x='14' y='13' width='36' height='3' rx='1.5' fill='%2315171d'/%3E%3C/svg%3E"><style>body{font:16px system-ui,sans-serif;max-width:560px;margin:24px auto;padding:0 16px;color:#16181d;background:#f3f2ef}
h1{font-size:24px}.card{background:#fff;border:1px solid #ddd;border-radius:10px;padding:16px;margin:12px 0}label{display:block;margin:10px 0 4px;font-weight:600}
input{width:100%;padding:10px;border:1px solid #ccc;border-radius:8px;box-sizing:border-box;font:inherit}input[type=checkbox]{width:auto;padding:0;margin:0 8px 0 0;vertical-align:middle}button{margin-top:14px;padding:12px 18px;border:0;border-radius:8px;background:#d9471f;color:#fff;font:600 16px system-ui;cursor:pointer}button[disabled]{opacity:.4;cursor:default}
.ok{color:#137333;font-weight:600}.bad{color:#b3261e;font-weight:600}small{color:#666}.fl{margin:8px 0 0}.flr{display:flex;gap:8px;align-items:center;flex-wrap:wrap}.fll{min-width:120px}.fls{flex:1;min-width:180px;margin:0;padding:10px 12px;text-align:left;font-weight:400;background:transparent;color:inherit;border:1px solid #ccc;border-radius:8px;display:flex;align-items:center}.flt{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.bx{gap:8px;align-items:center;flex-wrap:wrap;margin:6px 0 0 128px}.fg{display:inline-flex;gap:6px;align-items:center;white-space:nowrap}.fg.wide{flex:1;min-width:220px}@media(max-width:560px){.bx,.brow .fl{margin-left:0!important}}.hlp{margin:6px 0 0;padding-left:20px;font-size:14px;color:#666}.hlp li{margin:6px 0}.flo{display:none;flex:1}.brow .flt,.brow form.fl .fll{display:none}.brow .flo{display:inline}.brow .fl{margin:6px 0 0 128px}.fls:after{content:"\25BE";margin-left:8px;opacity:.7}.flx{border-left:3px solid #cfcbc2;margin:8px 0 4px 6px;padding:2px 0 4px 12px}code{background:#eee;padding:2px 5px;border-radius:4px}:root{color-scheme:light dark}@media(prefers-color-scheme:dark){body{background:#121417;color:#eceef1}.card{background:#1b1e23;border-color:#2e333a}.flx{border-color:#3a4048}.fls{border-color:#3a4048!important}small{color:#9aa1ab}.hlp{color:#9aa1ab}code{background:#2e333a}input,textarea,select{background:#121417;color:#eceef1;border-color:#3a4048!important}.ok{color:#5fcf8f}.bad{color:#f08a5d}a{color:#f2c200}}</style><h1>BTL Print Bridge</h1>)HTML";

// "Print text" card: the browser draws the text, turns it into a black-and-white image and
// sends it in the printer's language (ZPL or TSPL) to /raw, which streams it to the printer.
const char TEXT_TOOL[] PROGMEM = R"HTML(<div class=card><b>Print text</b><br><small>Type a few words; they wrap and grow to fill the label. On a phone, use the simpler <a href=/say>phone page</a>.</small>
<textarea id=tt rows=3 style="width:100%;box-sizing:border-box;margin-top:8px;padding:10px;font:inherit;border:1px solid #ccc;border-radius:8px">FRAGILE</textarea>
<div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:8px">
<span>Label</span><input id=tw type=number step=0.1 min=0.5 value=4 style=width:70px><span>&times;</span><input id=th type=number step=0.1 min=0.5 value=6 style=width:70px><span>in</span>
<select id=to style="padding:9px;border-radius:8px"><option value=1>Sideways</option><option value=0>Upright</option></select>
<label style="display:inline;margin:0;font-weight:400"><input id=tb type=checkbox checked style=width:auto> Bold</label>
<select id=tl style="padding:9px;border-radius:8px" title="Printer language"><option>ZPL</option><option>TSPL</option></select></div>
<canvas id=tc style="display:block;max-width:100%;max-height:220px;margin:10px auto 0;border:1px solid #ccc;border-radius:6px;background:#fff;image-rendering:pixelated"></canvas>
<div style="display:flex;gap:8px;align-items:center;flex-wrap:wrap"><span>Copies</span><input id=tn type=number min=1 max=999 value=1 style=width:80px>
<button id=tp type=button style="margin:0">Print text</button><small id=tm></small></div>
<small>Prints blank or garbled? Switch ZPL/TSPL (use whichever test label worked). This box is the bridge's own setting, so it changes it for everything.</small></div>
<script>(function(){
var $=function(i){return document.getElementById(i)},K=['tw','th','to','tl','tb','tt'];
function st(k,v){try{if(v===undefined)return localStorage.getItem('btl_'+k);localStorage.setItem('btl_'+k,v)}catch(e){return null}}
K.forEach(function(k){var v=st(k);if(v!==null){if(k=='tb')$(k).checked=v=='1';else $(k).value=v}});
function draw(){var dpi=203,land=$('to').value=='1',W=Math.ceil(Math.round((parseFloat($('tw').value)||4)*dpi)/8)*8,H=Math.round((parseFloat($('th').value)||6)*dpi);
var c=$('tc');c.width=W;c.height=H;var x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,W,H);x.fillStyle='#000';
var aw=land?H:W,ah=land?W:H,m=Math.round(Math.min(aw,ah)*0.06),wt=$('tb').checked?'700 ':'400 ',F='px Arial,Helvetica,sans-serif',L=[],s=0,mw=aw-2*m;
// the biggest size where the words fit; words are only split when no size takes them whole
function wrap(z,cut){x.font=wt+z+F;var o=[],bad=false;$('tt').value.split('\n').forEach(function(l){var c='';l.split(' ').forEach(function(w){if(!w)return;
var j=c?c+' '+w:w;if(x.measureText(j).width<=mw){c=j;return}if(c)o.push(c);c=w;if(x.measureText(w).width>mw){if(!cut){bad=true;return}
while(c.length>1&&x.measureText(c).width>mw){var k=1;while(k<c.length&&x.measureText(c.slice(0,k+1)).width<=mw)k++;o.push(c.slice(0,k));c=c.slice(k)}}});o.push(c)});return bad?null:o}
for(var p=0;p<2&&!s;p++)for(var z=ah-2*m;z>=10;z*=.96){var o=wrap(z,p);if(o&&o.length*z*1.15<=ah-2*m){s=Math.floor(z);L=o;break}}
if(!s){s=10;L=wrap(10,1)}
x.save();if(land){x.translate(W,0);x.rotate(Math.PI/2)}x.font=wt+s+F;x.textAlign='center';x.textBaseline='middle';
var lh=s*1.15,top=ah/2-lh*(L.length-1)/2;L.forEach(function(l,i){x.fillText(l,aw/2,top+i*lh)});x.restore();return{x:x,W:W,H:H}}
function save(){K.forEach(function(k){st(k,k=='tb'?($(k).checked?'1':'0'):$(k).value)});draw()}
K.forEach(function(k){$(k).addEventListener('input',save)});$('tb').addEventListener('change',save);draw();
$('tp').onclick=function(){var r=draw(),W=r.W,H=r.H,bpr=W/8,d=r.x.getImageData(0,0,W,H).data,b=new Uint8Array(bpr*H),n=Math.max(1,parseInt($('tn').value)||1),job;
for(var y=0;y<H;y++)for(var i=0;i<W;i++)if(d[(y*W+i)*4]<128)b[y*bpr+(i>>3)]|=0x80>>(i&7);
if($('tl').value=='ZPL'){var h='';for(var j=0;j<b.length;j++)h+=(b[j]<16?'0':'')+b[j].toString(16);
job=['^XA^PW'+W+'^LL'+H+'^FO0,0^GFA,'+b.length+','+b.length+','+bpr+','+h.toUpperCase()+'^FS^PQ'+n+'^XZ']}
else{for(var j=0;j<b.length;j++)b[j]^=0xFF;var mm=function(v){return(v*25.4).toFixed(1)};
job=['SIZE '+mm(parseFloat($('tw').value)||4)+' mm,'+mm(parseFloat($('th').value)||6)+' mm\r\nGAP 3 mm,0 mm\r\nCLS\r\nBITMAP 0,0,'+bpr+','+H+',0,',b,'\r\nPRINT 1,'+n+'\r\n']}
var f=new FormData();f.append('f',new Blob(job),'label.prn');$('tm').textContent='Sending...';
fetch('/raw',{method:'POST',body:f}).then(function(r){return r.text()}).then(function(t){$('tm').textContent=t}).catch(function(){$('tm').textContent='Could not reach the bridge.'})};
})();</script><script>(function(){var t=document.getElementById('tl');if(!t)return;
t.addEventListener('change',function(){fetch('/set-lang?l='+t.value.toLowerCase())});
fetch('/settings.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){if(j.lang&&t.value!=j.lang.toUpperCase()){t.value=j.lang.toUpperCase();t.dispatchEvent(new Event('input'))}}).catch(function(){})})();</script>)HTML";

// "Stamp & print labels" card. The browser opens a PDF of 4x6 labels with the free PDF.js
// reader (loaded from cdnjs only when a file is picked), draws the item code onto each label
// and posts the finished picture to /label. The PDF never leaves this browser and this board.
const char STAMP_TOOL[] PROGMEM = R"HTML(<div class=card><b>Stamp &amp; print labels</b> <small>(if you haven't set up automatic labels)</small><br><small>Automatic labels (the print queue in Settings) add item codes like <b>G3</b> by themselves.
Selling somewhere that isn't set up for that yet? Download that site's labels as a 4x6 PDF, pick it here, type a code for each label, and print. The PDF is opened by this browser and sent only to this bridge, nowhere else.</small>
<input type=file id=sf accept=".pdf,application/pdf" style="margin-top:10px">
<div id=sx hidden>
<div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:10px"><span>All labels</span>
<input id=sa placeholder=G3 maxlength=24 style="width:110px;text-transform:uppercase">
<button id=sb type=button style="margin:0;background:#666">Set all</button><button id=se type=button style="margin:0;background:#666">Fill empty ones</button></div>
<div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:8px"><span>Text size</span><input id=sz type=range min=12 max=48 value=23 style="width:140px;padding:0"><small id=szv></small>
<button id=sr type=button style="margin:0;background:#999">Reset spot</button></div>
<small>Click on any label to move the code there (the right edge of the code goes where you click).</small>
<div id=sg style="display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:10px;margin-top:10px"></div>
<div style="display:flex;gap:8px;align-items:center;flex-wrap:wrap"><button id=sp type=button>Print labels</button><button id=ss type=button style="background:#999" hidden>Stop</button><small id=sm></small></div></div>
<small id=sn style="display:block;margin-top:8px"></small></div>
<script>(function(){
var $=function(i){return document.getElementById(i)},P=[],lastAll='',stop=false,busy=false,CDN='https://cdnjs.cloudflare.com/ajax/libs/pdf.js/3.11.174/';
var DEF={x:790/812,y:390/1218};
function st(k,v){try{if(v===undefined){var r=localStorage.getItem('btl_st_'+k);return r===null?null:JSON.parse(r)}localStorage.setItem('btl_st_'+k,JSON.stringify(v))}catch(e){return null}}
var pos=st('pos')||{x:DEF.x,y:DEF.y},size=st('size')||23;$('sz').value=size;$('szv').textContent=size+' pt';
function clean(v){return(v||'').toUpperCase().replace(/[^\x20-\x7E]/g,'').replace(/\s+/g,' ').trim().slice(0,24)}
function load(u){return new Promise(function(ok,no){var s=document.createElement('script');s.src=u;s.onload=ok;s.onerror=no;document.head.appendChild(s)})}
function libs(){return window.pdfjsLib?Promise.resolve():load(CDN+'pdf.min.js').then(function(){return load(CDN+'pdf.worker.min.js')})}
function px(p){return size*Math.max(p.cv.width,p.cv.height)/432}
function paint(p){var o=p.ov,r=p.cv.clientWidth/p.cv.width;o.textContent=p.code;o.style.display=p.code?'':'none';
o.style.left=pos.x*100+'%';o.style.top=pos.y*100+'%';o.style.fontSize=px(p)*r+'px';p.in.style.borderColor=p.code?'':'#d9471f'}
function all(){P.forEach(paint);var n=P.filter(function(p){return p.code}).length;
$('sm').textContent=P.length?(n==P.length?(n==1?'The label has a code.':'All '+P.length+' labels have a code.'):n+' of '+P.length+' labels have a code. The rest print without one.'):''}
function bw(cv){var x=cv.getContext('2d'),d=x.getImageData(0,0,cv.width,cv.height),a=d.data;
for(var i=0;i<a.length;i+=4){var v=(a[i]*77+a[i+1]*150+a[i+2]*29)>>8<160?0:255;a[i]=a[i+1]=a[i+2]=v;a[i+3]=255}x.putImageData(d,0,0)}
$('sf').onchange=function(){var f=this.files[0];if(!f)return;$('sn').textContent='Opening '+f.name+'...';
libs().then(function(){return f.arrayBuffer()}).then(function(b){return pdfjsLib.getDocument({data:new Uint8Array(b)}).promise}).then(function(doc){
P=[];$('sg').innerHTML='';$('sx').hidden=false;var i=1;
function next(){if(i>doc.numPages){$('sn').textContent=doc.numPages+' label'+(doc.numPages>1?'s':'')+' from '+f.name;all();return}
return doc.getPage(i).then(function(pg){var v1=pg.getViewport({scale:1}),vp=pg.getViewport({scale:1218/Math.max(v1.width,v1.height)});
var cv=document.createElement('canvas');cv.width=Math.round(vp.width);cv.height=Math.round(vp.height);
cv.style.cssText='display:block;width:100%;height:auto;cursor:crosshair';
var box=document.createElement('div'),wrap=document.createElement('div'),ov=document.createElement('div'),inp=document.createElement('input');
wrap.style.cssText='position:relative;border:1px solid #ccc;border-radius:4px;overflow:hidden;background:#fff';
ov.style.cssText='position:absolute;transform:translateX(-100%);white-space:nowrap;pointer-events:none;font-weight:700;font-family:Arial,Helvetica,sans-serif;line-height:1;background:#fff;color:#000;outline:2px solid #fff';
inp.placeholder='Label '+i+' code';inp.maxLength=24;inp.style.cssText='margin-top:6px;text-transform:uppercase;padding:8px';inp.setAttribute('aria-label','Code for label '+i);
wrap.appendChild(cv);wrap.appendChild(ov);box.appendChild(wrap);box.appendChild(inp);$('sg').appendChild(box);
var p={cv:cv,ov:ov,in:inp,code:''};P.push(p);var k=P.length;
inp.oninput=function(){p.code=clean(inp.value);all()};
inp.onkeydown=function(e){if(e.key=='Enter'){e.preventDefault();if(P[k])P[k].in.focus()}};
cv.onclick=function(e){var r=cv.getBoundingClientRect();pos={x:Math.min(1,Math.max(0,(e.clientX-r.left)/r.width)),y:Math.min(1,Math.max(0,(e.clientY-r.top)/r.height))};st('pos',pos);all()};
return pg.render({canvasContext:cv.getContext('2d'),viewport:vp}).promise.then(function(){bw(cv);paint(p);i++;return next()})})}
return next()}).catch(function(e){$('sn').textContent='Could not open that PDF'+(window.pdfjsLib?'':' (the PDF reader needs internet on this computer)')+'.'})};
function setAll(only){var c=clean($('sa').value);P.forEach(function(p){if(!only||!p.code){p.code=c;p.in.value=c}});lastAll=c;all()}
$('sb').onclick=function(){setAll(false)};$('se').onclick=function(){setAll(true)};
$('sa').oninput=function(){var c=clean(this.value);P.forEach(function(p){if(!p.code||p.code==lastAll){p.code=c;p.in.value=c}});lastAll=c;all()};
$('sa').onkeydown=function(e){if(e.key=='Enter'){e.preventDefault();setAll(true)}};
$('sz').oninput=function(){size=+this.value;$('szv').textContent=size+' pt';st('size',size);all()};
$('sr').onclick=function(){pos={x:DEF.x,y:DEF.y};st('pos',pos);all()};
window.addEventListener('resize',function(){P.forEach(paint)});
function stamped(p){var c=document.createElement('canvas');c.width=p.cv.width;c.height=p.cv.height;var x=c.getContext('2d');x.drawImage(p.cv,0,0);
if(p.code){var s=px(p);x.font='700 '+s+'px Arial,Helvetica,sans-serif';x.textBaseline='top';var w=x.measureText(p.code).width,X=pos.x*c.width,Y=pos.y*c.height,pd=s*0.12;
x.fillStyle='#fff';x.fillRect(X-w-pd,Y-pd,w+2*pd,s+2*pd);x.fillStyle='#000';x.textAlign='right';x.fillText(p.code,X,Y)}
return new Promise(function(ok){c.toBlob(ok,'image/png')})}
$('ss').onclick=function(){stop=true;$('sm').textContent='Stopping after this label...'};
$('sp').onclick=function(){if(busy||!P.length)return;busy=true;stop=false;$('sp').disabled=true;$('ss').hidden=false;var i=0;
function done(t){busy=false;$('sp').disabled=false;$('ss').hidden=true;$('sm').textContent=t}
(function one(){if(stop)return done('Stopped after '+i+' of '+P.length+'.');if(i>=P.length)return done('Printed all '+P.length+'.');
$('sm').textContent='Printing '+(i+1)+' of '+P.length+'...';
stamped(P[i]).then(function(b){var f=new FormData();f.append('f',b,'label.png');return fetch('/label',{method:'POST',body:f})})
.then(function(r){return r.text().then(function(t){if(!r.ok)throw t;i++;one()})})
.catch(function(t){done('Label '+(i+1)+' did not print: '+(typeof t=='string'?t:'could not reach the bridge.'))})})()};
})();</script>)HTML";

// "Print a file" card (1.23.0: prints one-off labels; "Load a file here" in a flier box turns it into that flier's loader). The browser turns a PDF (every page) or a picture into labels in the
// printer's language, set under Settings, and stores them in a flier slot through /flier-put.
// The file never leaves this browser and this board. PDF.js comes from cdnjs only when a PDF is picked.
const char FILE_TOOL[] PROGMEM = R"HTML(<div class=card><b id=ue>Print a file</b><br><small id=ui>Print a one-off label from a PDF or a picture (PNG, JPG, WebP, GIF, BMP). Each PDF page becomes one label, turned into black and white. To keep a file for the buttons, use <b>Load a file here</b> in a flier's box instead.</small>
<input type=file id=uf accept=".pdf,application/pdf,image/*,.png,.jpg,.jpeg,.jfif,.webp,.gif,.bmp" style="margin-top:10px">
<div id=ux hidden><div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:10px">
<span>Label</span><input id=uw type=number step=0.1 min=0.5 value=4 style=width:70px><span>&times;</span><input id=uh type=number step=0.1 min=0.5 value=6 style=width:70px><span>in</span>
<select id=ud style="padding:9px;border-radius:8px" title="Printer resolution"><option value=203>203 dpi</option><option value=300>300 dpi</option></select></div>
<small id=uq style="display:block;margin-top:6px;color:#f0b030"></small>
<div id=ua style="display:none;flex-wrap:wrap;gap:8px;align-items:center;margin-top:8px"><span>Save as</span><select id=us style="padding:9px;border-radius:8px"></select>
<input id=un placeholder="Name" maxlength=30 style="flex:1;min-width:120px"></div>
<div style="display:flex;gap:8px;align-items:center;margin-top:8px"><span>Darkness</span><input id=ut type=range min=60 max=230 value=160 style="width:140px;padding:0"></div>
<div id=ug style="display:grid;grid-template-columns:repeat(auto-fill,minmax(110px,1fr));gap:8px;margin-top:10px"></div>
<div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:10px"><span id=ub style="display:flex;gap:8px;align-items:center"><button id=up type=button style=margin:0>Print now</button><span>copies</span><input id=uc type=number min=1 max=20 value=1 style=width:60px></span>
<button id=uv type=button hidden style=margin:0>Save flier</button></div><small id=um></small></div></div>
<script>(function(){
// $ looks only inside this card: the Firmware card above uses some of the same ids (uf, uv, ug, um), and before
// 1.23.0 this card picked up the Firmware card's .bin file picker and Update button instead of its own.
var ROOT=document.currentScript.previousElementSibling,$=function(i){return ROOT.querySelector('#'+i)},CDN='https://cdnjs.cloudflare.com/ajax/libs/pdf.js/3.11.174/',SRC=[],META={fliers:[]};
function st(k,v){try{if(v===undefined)return localStorage.getItem('btl_u'+k);localStorage.setItem('btl_u'+k,v)}catch(e){return null}}
['w','h','d'].forEach(function(k){var v=st(k);if(v)$('u'+k).value=v});
// "Load a file here" in a flier's box: this card moves under that flier, with that slot picked
// ...and the card switches from printing to saving: one tool, two jobs, never both at once
function saving(n){var on=!!n;window.btlUslot=n||0;$('ua').style.display=on?'flex':'none';$('uv').hidden=!on;$('ub').style.display=on?'none':'flex';
$('ue').textContent=on?'Load a file into Flier '+n:'Print a file';$('ui').textContent=on?'Pick a PDF or a picture. Each PDF page becomes one label of this flier, turned into black and white and saved in its slot for the buttons.':'';if(!on)$('ui').innerHTML=PRINT_DESC}
var PRINT_DESC=$('ui').innerHTML;
document.querySelectorAll('button.lf').forEach(function(b){b.onclick=function(){var card=$('uf').closest('.card'),f=b.closest('form');
if(f&&card)f.after(card);saving(+b.dataset.n);if($('us').options.length)$('us').value=b.dataset.n;$('uf').value='';$('uf').click()}});
function load(u){return new Promise(function(ok,no){var s=document.createElement('script');s.src=u;s.onload=ok;s.onerror=no;document.head.appendChild(s)})}
function libs(){return window.pdfjsLib?Promise.resolve():load(CDN+'pdf.min.js').then(function(){return load(CDN+'pdf.worker.min.js')})}
function slots(){fetch('/fliers.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){META=j;var s=$('us'),have={};s.textContent='';
j.fliers.forEach(function(f){have[f.n]=f});for(var n=1;n<=7;n++){var o=document.createElement('option');o.value=n;o.textContent='Flier '+n+(have[n]?' (replaces '+(have[n].name||'what\'s there')+')':' (empty)');s.appendChild(o)}
for(n=1;n<=7;n++)if(!have[n]){s.value=n;break}if(window.btlUslot)s.value=window.btlUslot})}
function size(){var dpi=+$('ud').value;return{dpi:dpi,W:Math.ceil(Math.round((parseFloat($('uw').value)||4)*dpi)/8)*8,H:Math.round((parseFloat($('uh').value)||6)*dpi)}}
function shape(){var q=$('uq'),s=SRC[0];if(!q)return;q.textContent='';if(!s)return;   // a picture much squarer or longer than the label: say so
var sw=s.naturalWidth||s.width,sh=s.naturalHeight||s.height,lw=parseFloat($('uw').value)||4,lh=parseFloat($('uh').value)||6;if(!sw||!sh)return;
var r=(sw/sh)/(lw/lh);if(r>1.4||r<1/1.4)q.textContent='This '+(Math.abs(sw-sh)<sw*0.1?'picture is square':'picture is a different shape')+' but the label is '+lw+' \u00d7 '+lh+' in: check the Label size.'}
// A picture that says how big it is (a PNG's or JPEG's dots per inch, 150 or more): fill in the label size from it
function dpiOf(f){return f.slice(0,65536).arrayBuffer().then(function(a){var d=new DataView(a),n=a.byteLength;
if(n>24&&d.getUint32(0)==0x89504E47){for(var o=8;o+12<=n;){var len=d.getUint32(o),t=String.fromCharCode(d.getUint8(o+4),d.getUint8(o+5),d.getUint8(o+6),d.getUint8(o+7));
if(t=='pHYs'&&o+17<=n)return d.getUint8(o+16)==1?d.getUint32(o+8)*0.0254:0;if(t=='IDAT')return 0;o+=12+len}return 0}
if(n>18&&d.getUint16(0)==0xFFD8&&d.getUint32(6)==0x4A464946){var u=d.getUint8(13),x=d.getUint16(14);return u==1?x:u==2?x*2.54:0}return 0}).catch(function(){return 0})}
function draw(){var z=size(),g=$('ug');g.textContent='';SRC.forEach(function(src){var c=document.createElement('canvas');c.width=z.W;c.height=z.H;
var x=c.getContext('2d'),sw=src.width,sh=src.height,rot=(sw>sh)!=(z.W>z.H);x.fillStyle='#fff';x.fillRect(0,0,z.W,z.H);x.save();
if(rot){x.translate(z.W,0);x.rotate(Math.PI/2)}var aw=rot?z.H:z.W,ah=rot?z.W:z.H,k=Math.min(aw/sw,ah/sh);
x.drawImage(src,(aw-sw*k)/2,(ah-sh*k)/2,sw*k,sh*k);x.restore();var d=x.getImageData(0,0,z.W,z.H),a=d.data,t=+$('ut').value;
for(var i=0;i<a.length;i+=4){var v=(a[i]*77+a[i+1]*150+a[i+2]*29)>>8<t?0:255;a[i]=a[i+1]=a[i+2]=v;a[i+3]=255}x.putImageData(d,0,0);
c.style.cssText='width:100%;border:1px solid #ccc;border-radius:4px;background:#fff';g.appendChild(c)});shape()}
function save(){['w','h','d'].forEach(function(k){st(k,$('u'+k).value)});draw()}
['uw','uh','ud','ut'].forEach(function(i){$(i).addEventListener('input',save)});
$('uf').onchange=function(){var f=this.files[0];if(!f)return;$('um').textContent='Opening '+f.name+'...';SRC=[];
if(!$('un').value)$('un').value=f.name.replace(/\.[^.]+$/,'').slice(0,30);
var go=/pdf$/i.test(f.type)||/\.pdf$/i.test(f.name)?libs().then(function(){return f.arrayBuffer()}).then(function(b){return pdfjsLib.getDocument({data:new Uint8Array(b)}).promise}).then(function(doc){
var i=1;function next(){if(i>doc.numPages||i>20)return;return doc.getPage(i).then(function(pg){var v1=pg.getViewport({scale:1}),vp=pg.getViewport({scale:1800/Math.max(v1.width,v1.height)}),c=document.createElement('canvas');
c.width=Math.round(vp.width);c.height=Math.round(vp.height);return pg.render({canvasContext:c.getContext('2d'),viewport:vp}).promise.then(function(){SRC.push(c);i++;return next()})})}return next()})
:new Promise(function(ok,no){var im=new Image();im.onload=function(){SRC.push(im);ok()};im.onerror=no;im.src=URL.createObjectURL(f)}).then(function(){return dpiOf(f)}).then(function(dpi){
if(dpi<150||dpi>1200)return;var im=SRC[0],w=im.naturalWidth/dpi,h=im.naturalHeight/dpi;if(w<0.5||h<0.5||w>12||h>12)return;
var r=function(v){return String(Math.round(v*100)/100)};$('uw').value=r(w);$('uh').value=r(h);if(Math.abs(dpi-203)<2)$('ud').value='203';else if(Math.abs(dpi-300)<2)$('ud').value='300';
['w','h','d'].forEach(function(k){st(k,$('u'+k).value)});SRC.sized=r(w)+' \u00d7 '+r(h)+' in'});
go.then(function(){$('ux').hidden=false;slots();draw();$('um').textContent=SRC.length+' label'+(SRC.length>1?'s':'')+' from '+f.name+(SRC.sized?' (label size '+SRC.sized+', from the picture)':'')+'. Check the preview, then press '+(window.btlUslot?'Save flier.':'Print now.');var go2=$(window.btlUslot?'uv':'up');go2.scrollIntoView({behavior:'smooth',block:'center'});go2.focus({preventScroll:true})}).catch(function(){$('um').textContent='Could not open that file'+(window.pdfjsLib||!/pdf/i.test(f.name)?'':' (the PDF reader needs internet on this computer)')+'.'})};
function job(){var z=size(),W=z.W,H=z.H,bpr=W/8,B=32,zpl=(META.lang||'zpl')!='tspl',out=[],mm=function(v){return(v*25.4).toFixed(1)};
if(zpl)out.push('^XA^SZ2^JMA^MCY^PMN^PW'+W+'^MNW^LL'+H+'~JSN^JZY^LH0,0^LRN^XZ');
[].forEach.call($('ug').children,function(c){var d=c.getContext('2d').getImageData(0,0,W,H).data,b=new Uint8Array(bpr*H);
for(var y=0;y<H;y++)for(var i=0;i<W;i++)if(d[(y*W+i)*4]<128)b[y*bpr+(i>>3)]|=0x80>>(i&7);
if(zpl){out.push('^XA^PW'+W+'^LL'+H+'^LH0,0');for(var y0=0;y0<H;y0+=B){var r=Math.min(B,H-y0),s=b.subarray(y0*bpr,(y0+r)*bpr);if(!s.some(function(v){return v}))continue;
var h='';for(var j=0;j<s.length;j++)h+=(s[j]<16?'0':'')+s[j].toString(16);out.push('^FO0,'+y0+'^GFA,'+s.length+','+s.length+','+bpr+','+h.toUpperCase()+'^FS')}out.push('^XZ')}
else{out.push('SIZE '+mm(W/z.dpi)+' mm,'+mm(H/z.dpi)+' mm\r\nGAP 3 mm,0 mm\r\nDIRECTION 0\r\nCLS\r\n');for(var y0=0;y0<H;y0+=B){var r=Math.min(B,H-y0),s=b.slice(y0*bpr,(y0+r)*bpr);
if(!s.some(function(v){return v}))continue;for(var j=0;j<s.length;j++)s[j]^=0xFF;out.push('BITMAP 0,'+y0+','+bpr+','+r+',0,',s,'\r\n')}out.push('PRINT 1,1\r\n')}});
return new Blob(out)}
// Print now: the same black-and-white labels, sent straight to the printer (nothing is saved)
$('up').onclick=function(){var m=$('um'),btn=this,k=Math.max(1,Math.min(20,parseInt($('uc').value)||1)),one=job(),sent=0;if(!SRC.length)return;
btn.disabled=true;m.textContent='Printing...';(function next(){if(sent>=k){m.textContent='Sent to the printer'+(k>1?' ('+k+' copies)':'')+'.';btn.disabled=false;return}
var d=new FormData();d.append('f',one,'label.bin');fetch('/raw',{method:'POST',body:d}).then(function(r){return r.text()}).then(function(t){if(!/^Sent/.test(t))throw t;sent++;next()})
.catch(function(t){m.textContent=typeof t=='string'?t:'Could not reach the bridge.';btn.disabled=false})})()};
$('uv').onclick=function(){var n=+$('us').value,m=$('um'),btn=this,old=META.fliers.filter(function(f){return f.n==n})[0];if(!SRC.length)return;
if(old&&!confirm('Replace Flier '+n+(old.name?' "'+old.name+'"':'')+' with this file?'))return;
var d=new FormData();d.append('n',n);d.append('name',$('un').value);d.append('batch',old?old.batch:10);d.append('f',job(),'flier.bin');
btn.disabled=true;m.textContent='Saving...';fetch('/flier-put',{method:'POST',body:d}).then(function(r){return r.text()}).then(function(t){if(t!=='ok')throw t;m.textContent='Saved as Flier '+n+'. Reloading...';setTimeout(function(){location.hash='f'+n;location.reload()},800)})
.catch(function(t){m.textContent=typeof t=='string'?t:'Could not reach the bridge.';btn.disabled=false})};
})();</script>)HTML";

// "Firmware" card: the browser checks GitHub for a newer version, downloads it over HTTPS and
// uploads it to /update. A .bin file can also be uploaded by hand.
// "Copy or back up fliers" card. The browser does the work: it reads each flier from this board
// (/flier-file) and posts it to another board's /flier-put, or packs them into one backup file.
const char COPY_TOOL[] PROGMEM = R"HTML(<div class=card><b>Copy or back up fliers</b><br>
<small>Copies go into the same click slots and replace what's there. Fliers only print correctly on the same kind of printer they were saved for.</small>
<label>Which fliers</label><div id=ck style="display:flex;flex-direction:column;gap:2px"><small>Loading&hellip;</small></div>
<label>Send them to another board</label>
<div style="display:flex;gap:8px;align-items:center;flex-wrap:wrap"><select id=cb style="flex:1;min-width:180px;padding:10px;border:1px solid #ccc;border-radius:8px;font:inherit"><option value="">Searching&hellip;</option></select>
<button id=cf type=button style="margin:0;background:#666">Search again</button></div>
<input id=ca placeholder="or type its address, e.g. 192.168.1.50" style="margin-top:8px" aria-label="Other board's address">
<button id=cs type=button>Send fliers</button> <small id=cm></small>
<label style="margin-top:16px">Replacing this board?</label>
<small>Moves everything to the board picked above: all fliers, the settings (printer language, order queue, buttons) and this board's name. Your computers' printers, bookmarks and shortcuts then reach the new board with nothing to set up again. This board stops taking orders and gets a new name.</small><br>
<button id=hv type=button style="background:#666">Move everything to that board</button> <small id=hm></small>
<label style="margin-top:16px">Backup file</label>
<small>Save the ticked fliers and this board's settings (printer language, order queue address, buttons, name) to one file on this computer, or load a saved file onto this board. The queue token and Wi-Fi password are never put in the file.</small><br>
<button id=bd type=button style="background:#666">Download backup</button> <button id=br type=button style="background:#666">Restore backup</button>
<input id=bf type=file accept=".btlfliers" hidden> <small id=bm></small></div>
<script>(function(){
var $=function(i){return document.getElementById(i)},MAGIC='BTLFLIERS1';
function list(){return fetch('/fliers.json',{cache:'no-store'}).then(function(r){return r.json()})}
function get(n){return fetch('/flier-file?n='+n,{cache:'no-store'}).then(function(r){if(!r.ok)throw 'could not read flier '+n;return r.blob()})}
function put(base,f,blob){var d=new FormData();d.append('n',f.n);d.append('name',f.name||'');d.append('batch',f.batch||10);d.append('f',blob,'flier.bin');
return fetch(base+'/flier-put',{method:'POST',body:d}).then(function(r){return r.text().then(function(t){if(t!=='ok')throw(r.status==400?t:'that board needs its firmware updated first')})})}
function each(a,fn){return a.reduce(function(p,x,i){return p.then(function(){return fn(x,i)})},Promise.resolve())}
function say(m,e){return function(x){m.textContent=typeof x=='string'?x:(e||'Something went wrong.')}}
function nm(f){return 'Flier '+f.n+(f.name?' "'+f.name+'"':'')}
function boxes(){list().then(function(j){var c=$('ck');c.textContent='';if(!j.fliers.length){c.innerHTML='<small>No fliers saved on this board yet.</small>';return}
j.fliers.forEach(function(f){var l=document.createElement('label'),i=document.createElement('input');l.style.cssText='display:flex;gap:8px;align-items:center;margin:2px 0;font-weight:400';
i.type='checkbox';i.checked=true;i.value=f.n;i.style.width='auto';l.appendChild(i);l.appendChild(document.createTextNode(nm(f)));c.appendChild(l)})}).catch(function(){$('ck').innerHTML='<small>Could not read the fliers.</small>'})}
boxes();
function picked(fl){var on={};[].forEach.call(document.querySelectorAll('#ck input:checked'),function(i){on[i.value]=1});return fl.filter(function(f){return on[f.n]})}
function find(){var s=$('cb');s.innerHTML='<option value="">Searching&hellip;</option>';
fetch('/boards',{cache:'no-store'}).then(function(r){return r.json()}).then(function(b){s.innerHTML=b.length?'':'<option value="">No other boards found</option>';
b.forEach(function(x){var o=document.createElement('option');o.value=x.ip;o.textContent=x.name+' ('+x.ip+')';s.appendChild(o);
fetch('http://'+x.ip+'/fliers.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){o.textContent=x.name+' ('+x.ip+') \u00b7 '+(j.printer||'no printer plugged in')}).catch(function(){})})}).catch(function(){s.innerHTML='<option value="">Search failed</option>'})}
$('cf').onclick=find;find();
function target(){return($('ca').value.trim()||$('cb').value).replace(/^https?:\/\//,'').replace(/\/+$/,'')}
$('hv').onclick=function(){var m=$('hm'),btn=this,t=target(),base='http://'+t,me,all;if(!t){m.textContent='Pick a board or type its address first.';return}
list().then(function(j){me=j;all=j.fliers;return fetch(base+'/fliers.json',{cache:'no-store'}).then(function(r){return r.json()}).catch(function(){throw "Couldn't reach that board. Is it on, on the same Wi-Fi, and updated?"})})
.then(function(o){if(o.board==me.board)throw 'That is this board. Pick the new one.';
if(!confirm('Move everything to '+(o.board||t)+' ('+(o.printer||'no printer plugged in')+')?\n\nIt gets all '+all.length+' flier(s) (replacing its fliers in the same slots), this board\'s settings and buttons, and this board\'s name, '+me.board+', so your printers and bookmarks reach it.\n\nThis board stops taking orders and is renamed. Both boards restart.'))throw 'Cancelled.';
btn.disabled=true;return each(all,function(f,i){m.textContent='Sending flier '+(i+1)+' of '+all.length+'...';return get(f.n).then(function(b){return put(base,f,b)})})})
.then(function(){m.textContent='Handing over the settings and name...';return fetch('/handover?to='+encodeURIComponent(t),{method:'POST'}).then(function(r){return r.text().then(function(x){if(!r.ok)throw x;return x})})})
.then(function(x){m.textContent='Done. The new board restarts as '+me.board+' in about 10 seconds. This board is now '+x.slice(3)+'. Last step, on each Windows PC that prints to it: restart the PC once (or restart the Print Spooler service), because Windows remembers the old board\'s address until then.'})
.catch(say(m,'Moving failed. Nothing was renamed.')).then(function(){btn.disabled=false})};
$('cs').onclick=function(){var m=$('cm'),t=target();
if(!t){m.textContent='Pick a board or type its address first.';return}
if(t==location.host){m.textContent="That's this board.";return}
var base='http://'+t,fl,btn=this;
var me;list().then(function(j){me=j;fl=picked(j.fliers);if(!j.fliers.length)throw 'No fliers saved on this board yet.';if(!fl.length)throw 'Tick at least one flier first.';
return fetch(base+'/fliers.json',{cache:'no-store'}).then(function(r){return r.json()}).catch(function(){throw "Couldn't reach that board. Is it on, on the same Wi-Fi, and updated?"})})
.then(function(o){var old={};(o.fliers||[]).forEach(function(f){old[f.n]=f});
var msg='Send to '+(o.board||t)+' ('+(o.printer||'no printer plugged in')+')?\n\nCopying: '+fl.map(nm).join(', ')+'\n\nOn that board this replaces: '+fl.map(function(f){return old[f.n]?nm(old[f.n]):'Flier '+f.n+' (empty)'}).join(', ');
if(o.lang&&me.lang&&o.lang!=me.lang&&parseFloat((o.version||'0').replace(/^1\./,''))<37)msg+='\n\nCareful: that board is set to '+o.lang.toUpperCase()+' and this one to '+me.lang.toUpperCase()+', so these fliers will probably print garbage there. Update that board first: from version 1.37 it translates them by itself.';
if(!confirm(msg))throw 'Cancelled.';
btn.disabled=true;return each(fl,function(f,i){m.textContent='Sending '+(i+1)+' of '+fl.length+'...';return get(f.n).then(function(b){return put(base,f,b)})})})
.then(function(){m.textContent='Done. Sent '+fl.length+' flier(s).'}).catch(say(m,"Sending failed. Check the other board is on and try again.")).then(function(){btn.disabled=false})};
$('bd').onclick=function(){var m=$('bm'),meta,parts=[];
list().then(function(j){meta=j;j.fliers=picked(j.fliers);return fetch('/settings.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(st){meta.settings=st}).catch(function(){})})
.then(function(){if(!meta.fliers.length&&!meta.settings)throw 'Tick at least one flier first.';m.textContent='Reading fliers...';var j=meta;
return each(j.fliers,function(f){return get(f.n).then(function(b){f.size=b.size;parts.push(b)})})})
.then(function(){var a=document.createElement('a');a.href=URL.createObjectURL(new Blob([MAGIC+'\n',JSON.stringify(meta)+'\n'].concat(parts)));
a.download=(meta.board||'btl')+'-backup.btlfliers';document.body.appendChild(a);a.click();a.remove();m.textContent='Saved '+meta.fliers.length+' flier(s)'+(meta.settings?' and the settings':'')+' to your Downloads.'}).catch(say(m,'Backup failed.'))};
$('br').onclick=function(){$('bf').value='';$('bf').click()};
$('bf').onchange=function(){var file=this.files[0],m=$('bm');if(!file)return;
file.arrayBuffer().then(function(buf){var u=new Uint8Array(buf),a=u.indexOf(10),b=u.indexOf(10,a+1),dec=new TextDecoder();
if(a<0||b<0||dec.decode(u.subarray(0,a))!==MAGIC)throw "That isn't a BTL flier backup file.";
var meta=JSON.parse(dec.decode(u.subarray(a+1,b))),at=b+1,fl=meta.fliers;
fl.forEach(function(f){f.blob=new Blob([u.subarray(at,at+f.size)]);at+=f.size});
if(at!==u.length)throw 'That backup file is damaged.';
var st=meta.settings,restart=false;
if(fl.length&&!confirm('Load '+fl.length+' flier(s) onto this board? Fliers in the same slots are replaced.'))fl=[];
return each(fl,function(f,i){m.textContent='Loading '+(i+1)+' of '+fl.length+'...';return put('',f,f.blob)}).then(function(){
if(!st||!confirm('Also load the settings from this backup (printer language, order queue address, button setup)?'+(st.token?'\n\nThe queue token is never saved in backups, so type it again under Settings afterwards.':'')))return;
var q='lang='+encodeURIComponent(st.lang||'')+'&qurl='+encodeURIComponent(st.qurl||'');(st.buttons||[]).forEach(function(a,i){q+='&a'+(i+1)+'='+a});(st.links||[]).forEach(function(u,i){q+='&u'+(i+1)+'='+encodeURIComponent(u||'')});(st.extra||[]).forEach(function(o,i){for(var k in o)q+='&'+k+(i+1)+'='+encodeURIComponent(o[k])});if(st.tz)q+='&tz='+encodeURIComponent(st.tz);if(st.dbl!==undefined)q+='&dbl='+st.dbl;if(st.bootrows!==undefined)q+='&bootrows='+st.bootrows;
return list().then(function(cur){if(st.host&&st.host!=cur.board&&confirm('Also give this board the name '+st.host+'?\n\nOnly do this if that board is gone (for example, it broke): your computers\' printers and bookmarks will then find this board. It restarts.'))q+='&host='+encodeURIComponent(st.host);
return fetch('/settings-put',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:q}).then(function(r){return r.text()}).then(function(t){if(t!='ok'&&t!='restart')throw t;restart=t=='restart'})})})
.then(function(){m.textContent=restart?'Done. The board is restarting under its new name; this page reloads there in about 15 seconds.':'Done. Reloading...';
setTimeout(function(){if(restart&&st&&st.host)location.href='http://'+st.host+'.local/';else location.reload()},restart?15000:800)})})
.catch(say(m,"Couldn't load that file."))};
})();</script>)HTML";

// "Button test" card: shows each button lighting up live while you press it, straight from the pins.
const char PIN_TOOL[] PROGMEM = R"HTML(<div class=card><b>Button test</b><br><small>Press each button: its box should turn green while it's held down and go grey when you let go.
A box that never turns green means that button's wire isn't reaching its pin (or its ground side isn't connected). A box that stays green means that pin is touching ground all the time. <b>Each press still does its job</b> (prints its flier), so unplug the printer first if you don't want labels while testing.</small>
<div id=pt style="display:flex;flex-wrap:wrap;gap:8px;margin-top:10px"></div><small id=pm></small></div>
<script>(function(){var box=document.getElementById('pt'),m=document.getElementById('pm');
function cell(t,s,a){return '<div style="min-width:64px;padding:8px 6px;border-radius:8px;text-align:center;font-weight:700;background:'+(a?'#2e7d32':'#ddd')+';color:'+(a?'#fff':'#333')+'">'+t+'<br><small style="font-weight:400;color:inherit">'+s+'</small></div>'}
function tick(){if(document.hidden){setTimeout(tick,1000);return}fetch('/pins',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){
var h=cell('BOOT','GPIO 0',j.boot);j.keys.forEach(function(k,i){h+=cell('Key '+(i+1),'GPIO '+j.pins[i],k)});box.innerHTML=h;m.textContent='';setTimeout(tick,150)})
.catch(function(){m.textContent='Lost contact with the board, retrying...';setTimeout(tick,1000)})}tick();})();</script>)HTML";

const char LOG_TOOL[] PROGMEM = R"HTML(<div class=card><b>Troubleshooting log</b><br><small>Something not working? Click <b>Copy log</b> and paste it into a GitHub issue or an AI chat when you look for help.
It has no passwords, no Wi-Fi name and nothing from your labels. It's kept through restarts and unplugging, so it also shows what happened before the last one. <a href=/log-file>Download the full saved log</a></small><br>
<button id=lc type=button>Copy log</button> <button id=lr type=button style="background:#666">Refresh</button> <small id=lm></small>
<textarea id=lt readonly rows=10 wrap=off style="width:100%;box-sizing:border-box;margin-top:10px;padding:8px;border:1px solid #ccc;border-radius:8px;font:12px ui-monospace,Consolas,monospace;white-space:pre"></textarea></div>
<script>(function(){
var $=function(i){return document.getElementById(i)},t=$('lt'),m=$('lm');
function load(){return fetch('/log').then(function(r){return r.text()}).then(function(x){t.value=x;t.scrollTop=t.scrollHeight})}
$('lr').onclick=function(){load().then(function(){m.textContent='Updated.'}).catch(function(){m.textContent="Couldn't load the log."})};
$('lc').onclick=function(){load().catch(function(){}).then(function(){t.focus();t.select();var ok=false;try{ok=document.execCommand('copy')}catch(e){}
m.textContent=ok?'Copied. Paste it into your message.':'Select the text below and press Ctrl+C.'})};
load().catch(function(){});
})();</script>)HTML";

const char FW_TOOL[] PROGMEM = R"HTML(<div class=card><b>Firmware</b> <small>version %VER% &middot; <a href="https://github.com/BTLtech1/esp32-label-printer-bridge/commits/main" target=_blank rel=noopener>What's new</a> &middot; <a href="https://github.com/BTLtech1/esp32-label-printer-bridge" target=_blank rel=noopener>Project on GitHub</a></small><br><span id=uv><small>Checking for updates&hellip;</small></span>
<details style=margin-top:8px><summary style=cursor:pointer><small>Update from a file</small></summary><input id=uf type=file accept=.bin style=margin-top:8px><button id=ub type=button>Install file</button></details></div>
<script>(function(){
var $=function(i){return document.getElementById(i)},CUR='%VER%',BASE='https://btltech1.github.io/esp32-label-printer-bridge/';
function newer(a,b){a=a.split('.').map(Number);b=b.split('.').map(Number);for(var i=0;i<3;i++){if((a[i]||0)!=(b[i]||0))return(a[i]||0)>(b[i]||0)}return false}
function send(blob,msg){msg.textContent='Installing... (about 30 seconds, keep this page open)';var f=new FormData();f.append('f',blob,'update.bin');
fetch('/update',{method:'POST',body:f}).then(function(r){return r.text().then(function(t){if(!r.ok)throw t;msg.textContent='Updated! Restarting... this page reloads in 20 seconds.';setTimeout(function(){location.reload()},20000)})})
.catch(function(e){msg.textContent='Update failed: '+e})}
fetch(BASE+'version.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){
if(!newer(j.version,CUR)){$('uv').innerHTML='<small class=ok>Up to date.</small>';return}
$('uv').innerHTML='<b>Version '+j.version+' is available.</b> <button id=ug type=button>Update now</button> <small id=um></small>';
$('ug').onclick=function(){var m=$('um');this.disabled=true;m.textContent='Downloading...';
fetch(BASE+'firmware/btl-print-bridge-update.bin',{cache:'no-store'}).then(function(r){if(!r.ok)throw 'download failed';return r.blob()}).then(function(b){send(b,m)}).catch(function(e){m.textContent='Update failed: '+e})}
}).catch(function(){$('uv').innerHTML="<small>Couldn't check for updates (no internet?).</small>"});
$('ub').onclick=function(){var f=$('uf').files[0];if(f)send(f,$('uv'))};
})();</script>)HTML";

// Windows setup script, served at /windows.ps1 with this bridge's IP filled in.
// Run from an Administrator PowerShell:  irm http://<bridge-ip>/windows.ps1 | iex
const char WIN_SCRIPT[] PROGMEM = R"PS(
$ip = '%IP%'
Write-Host ''
Write-Host 'BTL Print Bridge: add your label printer over Wi-Fi' -ForegroundColor Cyan
$me = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
  Write-Host 'This needs an Administrator window: right-click Start > Terminal (Admin), then paste the line again.' -ForegroundColor Yellow; return }
$skip  = 'Microsoft|OneNote|Fax|XPS|PDF|Send To|Remote Desktop|Generic / Text'
$label = 'ZPL|TSPL|EPL|Label|Thermal|Rollo|Zebra|RONGTA|Xprinter|MUNBYN|iDPRT|Phomemo|HPRT|POLONO|Jadens|Nelko|Beeprt|4BARCODE|TSC|Godex|DYMO|Brother QL|Arkscan|Zjiang'
$all = @(Get-PrinterDriver | Where-Object { $_.Name -notmatch $skip } | Select-Object -ExpandProperty Name -Unique)
$drivers = @($all | Where-Object { $_ -match $label }) + @($all | Where-Object { $_ -notmatch $label })
if ($drivers.Count -eq 0) {
  Write-Host "No printer drivers found. Install your label printer's driver first (plug the printer into this PC by USB once, or run the maker's installer), then run this again." -ForegroundColor Yellow; return }
Write-Host ''
Write-Host 'Which driver is for your label printer? (label printer drivers are listed first)'
for ($i = 0; $i -lt $drivers.Count; $i++) { Write-Host ('  [{0}] {1}' -f ($i + 1), $drivers[$i]) }
# The bridge knows the printer's USB ID; find the installed driver made for it.
$hwid = '%HWID%'
$best = 0
if ($hwid) {
  for ($i = 0; $i -lt $drivers.Count; $i++) {
    $inf = (Get-PrinterDriver -Name $drivers[$i] -ErrorAction SilentlyContinue | Select-Object -First 1).InfPath
    if ($inf -and (Test-Path $inf) -and (Select-String -Path $inf -Pattern $hwid -SimpleMatch -Quiet)) { $best = $i + 1; break } } }
if ($best) {
  Write-Host ''
  Write-Host ("Found the driver for your printer: [{0}] {1}" -f $best, $drivers[$best - 1]) -ForegroundColor Green
  $pick = Read-Host 'Press Enter to use it (or type a different number)'
  if ([string]::IsNullOrWhiteSpace($pick)) { $pick = "$best" }
} else {
  $pick = Read-Host 'Type its number and press Enter'
}
$n = 0
if (-not [int]::TryParse("$pick", [ref]$n) -or $n -lt 1 -or $n -gt $drivers.Count) { Write-Host 'That number is not in the list. Paste the line again to retry.' -ForegroundColor Yellow; return }
$driver = $drivers[$n - 1]
# Prefer the bridge's name, which keeps working if the router gives it a new IP address.
$addr = $ip
$nm = '%NAME%.local'
try { $t = New-Object Net.Sockets.TcpClient; if ($t.ConnectAsync($nm, 9100).Wait(4000)) { $addr = $nm }; $t.Close() } catch {}
if ($addr -eq $nm) { Write-Host "Using the bridge's name ($nm), so it keeps working even if its IP address changes." }
else { Write-Host "Couldn't reach $nm by name, using the IP address $ip. Tip: reserve this IP in your router so it never changes." -ForegroundColor Yellow }
# One printer entry per bridge: reuse the entry that already points at this bridge, otherwise pick a free name.
# Named after the printer (e.g. "PM-241 (Wi-Fi)"), or "Label Printer (Wi-Fi)" if it has no name.
$model = '%PRODUCT%'
$base = 'Label Printer'; if ($model) { $base = $model }
$ex = Get-Printer | Where-Object { $_.PortName -eq $ip -or $_.PortName -eq $nm } | Select-Object -First 1
$old = $null; if ($ex) { $old = $ex.Name }
# Suggest a name: keep a name you chose before, but replace an old generic "Label Printer (Wi-Fi)" with the printer's own name.
if ($old -and -not ($old -like 'Label Printer*(Wi-Fi)' -and $model)) { $suggest = $old }
else { $suggest = "$base (Wi-Fi)"; $k = 2; while ($suggest -ne $old -and (Get-Printer -Name $suggest -ErrorAction SilentlyContinue)) { $suggest = "$base $k (Wi-Fi)"; $k++ } }
Write-Host ''
$typed = Read-Host "Name for this printer in Windows (press Enter for '$suggest', or type your own)"
$name = $suggest
if (-not [string]::IsNullOrWhiteSpace($typed)) { $name = ($typed.Trim() -replace '[\\,!]', '') }
if ($name -ne $old -and (Get-Printer -Name $name -ErrorAction SilentlyContinue)) {
  Write-Host "There's already a printer called '$name'. Paste the line again and pick another name." -ForegroundColor Yellow; return }
try {
  if (-not (Get-PrinterPort -Name $addr -ErrorAction SilentlyContinue)) { Add-PrinterPort -Name $addr -PrinterHostAddress $addr -PortNumber 9100 -ErrorAction Stop }
  if ($addr -ne $ip) {
    Get-Printer | Where-Object { $_.PortName -eq $ip -and $_.Name -ne $old } | ForEach-Object {
      Set-Printer -Name $_.Name -PortName $addr; Write-Host ("Also switched '" + $_.Name + "' to $addr") } }
  if ($old) {
    Get-PrintJob -PrinterName $old -ErrorAction SilentlyContinue | Remove-PrintJob -ErrorAction SilentlyContinue
    Remove-Printer -Name $old -ErrorAction Stop }
  Add-Printer -Name $name -DriverName $driver -PortName $addr -ErrorAction Stop
} catch { Write-Host ('Something went wrong: ' + $_.Exception.Message) -ForegroundColor Red; return }
Write-Host ''
Write-Host "Added '$name'." -ForegroundColor Green
Write-Host 'Last step: in the window that opens, set the paper size to your labels (for example 4 x 6 in / 100 x 150 mm) and click OK.'
Start-Process rundll32.exe -ArgumentList "printui.dll,PrintUIEntry /e /n `"$name`"" -Wait
Get-CimInstance Win32_Printer -Filter "Name='$name'" | Invoke-CimMethod -MethodName PrintTestPage | Out-Null
Write-Host "Sent a test page. Done! Choose '$name' when you print from any app." -ForegroundColor Green
# Optional desktop shortcut to this bridge's page (saved fliers, status, updates), then open the page once.
$url = "http://$addr/"
Write-Host ''
$want = Read-Host "Want a desktop shortcut to the bridge's page (saved fliers, updates)? Type Y and press Enter, or just press Enter to skip"
if ($want -match '^\s*y') {
  try {
    $desk = [Environment]::GetFolderPath('Desktop')
    $lnk = Join-Path $desk ((('BTL Print Bridge - ' + $name) -replace '[\\/:*?"<>|]', '') + '.url')
    Set-Content -Path $lnk -Encoding ASCII -Value "[InternetShortcut]`r`nURL=$url`r`nIconFile=C:\Windows\System32\shell32.dll`r`nIconIndex=16`r`n"
    Write-Host ("Made a desktop shortcut: '" + [IO.Path]::GetFileNameWithoutExtension($lnk) + "'.")
  } catch { Write-Host "Couldn't make the shortcut. You can open $url in your browser instead." -ForegroundColor Yellow }
}
Write-Host "Opening the bridge's page: $url"
Start-Process explorer.exe $url   # explorer opens it in your normal (not Administrator) browser
$global:BTLOpened = $true
)PS";

void handleWinScript() {
  String sc = FPSTR(WIN_SCRIPT);
  sc.replace("%IP%", WiFi.localIP().toString());
  sc.replace("%NAME%", hostName);
  char hw[24] = "";
  if (printerReady && usbVid) snprintf(hw, sizeof hw, "VID_%04X&PID_%04X", usbVid, usbPid);
  sc.replace("%HWID%", hw);
  String model; for (char ch : printerModel) if (isalnum((unsigned char)ch) || ch == ' ' || ch == '-' || ch == '_' || ch == '.') model += ch;
  model.trim();
  sc.replace("%PRODUCT%", printerReady ? model : String(""));
  web.send(200, "text/plain", sc);
}

String statusHtml() {
  String h = "<b>Printer:</b> ";
  h += !printerReady ? String("<span class=bad>not connected</span>")
     : printerTrouble ? "<span class=bad>stopped responding</span> " + htmlEsc(printerName) + "<br><small>The last print didn't get through. Turn the printer off and on, then try again. A shorter USB cable often fixes this too. "
                        "If it keeps happening, the printer probably needs 5 V from the board (bridge the USB-OTG pads) or a different cable. The Troubleshooting log below has details.</small>"
     : "<span class=ok>connected</span> " + htmlEsc(printerName);
  h += "<br><b>Wi-Fi:</b> " + (setupMode ? String("setup mode") : htmlEsc(onTravelWifi ? cfgTravelSsid : cfgSsid) + (onTravelWifi ? " (travel Wi-Fi)" : "") + " &middot; " + WiFi.localIP().toString() + " &middot; " + hostName + ".local");
  h += "<br><b>Jobs printed:</b> " + String(jobsPrinted) + "<br><b>Last event:</b> " + htmlEsc(lastEvent);
  if (jobLeft)
    h += "<br><b class=ok>Printing " + htmlEsc(flierLabel(jobFlier)) + ": " + String(jobDone) + " done, " + String(jobLeft) + " to go</b> "
         "<form method=post action=/flier style=display:inline><button name=do value=stop style=\"margin:0 0 0 8px;padding:6px 12px\">Stop</button></form>";
  if (captureSlot && millis() < captureUntil)
    h += "<br><b class=ok>Waiting for your next print to save as " + htmlEsc(flierLabel(captureSlot)) + "&hellip;</b>";
  return h;
}

void handleStatus() { web.send(200, "text/html", statusHtml()); }

// The other slots, for a flier's "Move to" list.
String moveOptions(int n) {
  String o;
  for (int k = 1; k <= FLIER_COUNT; k++) if (k != n)
    o += "<option value=" + String(k) + ">" + String(k) + (k == 1 ? " click" : " clicks") + (flierSize(k) ? " (swaps with " + htmlEsc(flierLabel(k)) + ")" : String(" (empty)")) + "</option>";
  return o;
}

// ---- copying fliers to another board, and backup files (driven by the page's COPY_TOOL script)
static String jsonEsc(const String &s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) { char c = s[i]; if (c == '"' || c == '\\') { o += '\\'; o += c; } else if ((uint8_t)c >= 0x20) o += c; }
  return o;
}
// A JavaScript string literal that is safe inside a <script> tag
static String jsStr(const String &s) { String o = "\"" + jsonEsc(s) + "\""; o.replace("<", "\\u003c"); return o; }

// Which fliers this board holds. Readable from another board's page, so it can check before sending.
void handleFliersJson() {
  String j = "{\"board\":\"" + hostName + "\",\"version\":\"" FIRMWARE_VERSION "\",\"printer\":\"" + jsonEsc(printerReady ? printerName : String("")) + "\",\"lang\":\"" + jsonEsc(cfgLang) + "\",\"fliers\":[";
  bool first = true;
  for (int n = 1; n <= FLIER_COUNT; n++) {
    size_t z = flierSize(n);
    if (!z) continue;
    j += String(first ? "" : ",") + "{\"n\":" + String(n) + ",\"batch\":" + String(flierBatch[n]) + ",\"size\":" + String(z) + ",\"name\":\"" + jsonEsc(flierName[n]) + "\"}";
    first = false;
  }
  j += "]}";
  web.sendHeader("Access-Control-Allow-Origin", "*");
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", j);
}

// One saved flier's raw print data.
void handleFlierFile() {
  int n = web.arg("n").toInt();
  if (n < 1 || n > FLIER_COUNT || !flierSize(n)) { web.send(404, "text/plain", "No flier in that slot."); return; }
  File f = FFat.open(flierPath(n));
  web.sendHeader("Cache-Control", "no-store");
  web.streamFile(f, "application/octet-stream");
  f.close();
}

// Receives one flier (from another board's page or a backup file) into slot n.
File putFile; bool putOk = false; size_t putBytes = 0;
void handleFlierPutUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) { FFat.remove("/put.tmp"); putFile = FFat.open("/put.tmp", FILE_WRITE); putOk = (bool)putFile; putBytes = 0; }
  else if (u.status == UPLOAD_FILE_WRITE) { if (putOk && putFile.write(u.buf, u.currentSize) != u.currentSize) putOk = false; putBytes += u.currentSize; }
  else if (u.status == UPLOAD_FILE_END) { if (putFile) putFile.close(); }
  else if (u.status == UPLOAD_FILE_ABORTED) { if (putFile) putFile.close(); putOk = false; }
}
void handleFlierPutDone() {
  web.sendHeader("Access-Control-Allow-Origin", "*");
  int n = web.arg("n").toInt();
  const char *why = nullptr;
  if (n < 1 || n > FLIER_COUNT) why = "That board has no such flier slot.";
  else if (jobLeft || captureSlot) why = "That board is busy printing or saving a flier. Try again in a moment.";
  else if (!putOk || !putBytes) why = "The flier didn't arrive in one piece (storage full?).";
  if (!why) {
    String path = flierPath(n);
    bool had = FFat.exists(path);
    FFat.remove("/old.tmp");
    if (had && !FFat.rename(path, "/old.tmp")) why = "Couldn't replace the flier that's there (is it printing?).";
    else if (!FFat.rename("/put.tmp", path)) { why = "Couldn't store the flier."; if (had) FFat.rename("/old.tmp", path); }
    else FFat.remove("/old.tmp");
  }
  putOk = false;
  if (why) { FFat.remove("/put.tmp"); logEvent(String("Flier copy refused: ") + why); web.send(400, "text/plain", why); return; }
  String nm = web.arg("name"); nm.trim(); nm = nm.substring(0, 30);
  int b = constrain((int)web.arg("batch").toInt(), 1, 999);
  flierName[n] = nm; flierBatch[n] = b;
  Preferences p; p.begin("btl", false);
  p.putString(("f" + String(n)).c_str(), nm); p.putInt(("b" + String(n)).c_str(), b); p.end();
  logEvent("Received " + flierLabel(n) + " into slot " + String(n) + " (" + String(putBytes / 1024 + 1) + " KB)");
  web.send(200, "text/plain", "ok");
}

// ---- replacing a board: the old board hands its name, settings and buttons to the new one (fliers go
// separately, through /flier-put). The new board then answers to the old name, so Windows printers,
// bookmarks and shortcuts made for the old board keep working with nothing to set up again.
// ---- page password
static String hexOf(const uint8_t *b, size_t n) { static const char H[] = "0123456789abcdef"; String o; for (size_t i = 0; i < n; i++) { o += H[b[i] >> 4]; o += H[b[i] & 15]; } return o; }
static String randHex(int bytes) { uint8_t b[32]; for (int i = 0; i < bytes; i++) b[i] = esp_random() & 0xFF; return hexOf(b, bytes); }
static String pwDigest(const String &salt, const String &pw) {
  uint8_t out[32]; String in = salt + ":" + pw;
  mbedtls_sha256((const unsigned char *)in.c_str(), in.length(), out, 0);
  return hexOf(out, 32);
}
bool pwSet() { return pwHash.length() > 0; }
bool pwAuthed() {
  if (!pwSet()) return true;
  String c = web.header("Cookie"), want = "btlk=" + pwToken;
  int i = c.indexOf(want);
  return i >= 0 && (i + want.length() == c.length() || c[i + want.length()] == ';');
}
void pwCookie(bool on) {
  web.sendHeader("Set-Cookie", on ? "btlk=" + pwToken + "; Max-Age=31536000; Path=/; SameSite=Strict; HttpOnly" : String("btlk=; Max-Age=0; Path=/"));
}
void pwStore(const String &pw) {   // empty = remove the password
  Preferences p; p.begin("btl", false);
  if (pw.length()) { pwSalt = randHex(8); pwHash = pwDigest(pwSalt, pw); pwToken = randHex(16); p.putString("pws", pwSalt); p.putString("pwh", pwHash); p.putString("pwt", pwToken); }
  else { pwSalt = pwHash = pwToken = ""; p.remove("pws"); p.remove("pwh"); p.remove("pwt"); }
  p.end();
}
// Refuses a change when the page is locked for this browser. Returns true when it answered (locked).
bool pwBlocked() {
  if (pwAuthed()) return false;
  web.sendHeader("Access-Control-Allow-Origin", "*");
  web.send(403, "text/html", "<!doctype html><meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">"
           "<p style=\"font:16px system-ui;margin:24px\"><b>This bridge has a page password.</b><br>You can print without it, but changing settings needs it. "
           "<a href=\"/\">Go back</a> and unlock it at the top of the page.</p>");
  return true;
}
void handleUnlock() {
  if (pwSet() && pwDigest(pwSalt, web.arg("pw")) == pwHash) { pwCookie(true); logEvent("Page unlocked in a browser"); web.sendHeader("Location", "/"); web.send(303); return; }
  delay(1500);   // slows down guessing
  logEvent("Page unlock: wrong password");
  web.sendHeader("Location", "/?pw=bad"); web.send(303);
}
void handleLockBrowser() { pwCookie(false); web.sendHeader("Location", "/"); web.send(303); }

// ---- built-in button actions: counter labels, settings in and out
// Letters count like spreadsheet columns: 1 = A, 26 = Z, 27 = AA.
String counterLetters(int n) { String r; while (n > 0) { n--; r = (char)('A' + n % 26) + r; n /= 26; } return r; }
int counterLettersValue(const String &t) { int v = 0; for (size_t i = 0; i < t.length(); i++) { char c = toupper(t[i]); if (c < 'A' || c > 'Z' || v > 1000000) return 0; v = v * 26 + (c - 'A' + 1); } return v; }
String counterText(const BtnCfg &c, int n) {
  if (c.cfmt == 1) return counterLetters(n);
  if (c.cfmt == 2) { int per = max(1, c.cper); return counterLetters((n - 1) / per + 1) + String((n - 1) % per + 1); }
  return String(n);
}
// What someone types in "Next" (5, E or B3) back to the counter's position; 0 = not understood.
int counterParse(const BtnCfg &c, String t) {
  t.trim(); t.toUpperCase();
  if (!t.length()) return 0;
  if (c.cfmt == 1) return counterLettersValue(t);
  if (c.cfmt == 2) {
    size_t k = 0; while (k < t.length() && isalpha((unsigned char)t[k])) k++;
    int L = counterLettersValue(t.substring(0, k)), N = t.substring(k).toInt(), per = max(1, c.cper);
    if (!L || N < 1 || N > per) return 0;
    return (L - 1) * per + N;
  }
  int v = t.toInt(); return v > 0 ? v : 0;
}
void putBtnInt(Preferences &p, const char *key, int i, int v) { p.putInt((String(key) + String(i)).c_str(), v); }
void putBtnStr(Preferences &p, const char *key, int i, const String &v) { p.putString((String(key) + String(i)).c_str(), v); }
void loadBtnCfg(Preferences &p, int i) {
  BtnCfg &c = bcfg[i]; String n = String(i);
  c.words = p.getString(("dw" + n).c_str(), c.words); c.days = p.getInt(("dd" + n).c_str(), c.days);
  c.prefix = p.getString(("cp" + n).c_str(), c.prefix); c.cnext = max(1, (int)p.getInt(("cn" + n).c_str(), c.cnext));
  c.cfmt = constrain(p.getInt(("cf" + n).c_str(), c.cfmt), 0, 2); c.cper = constrain(p.getInt(("cl" + n).c_str(), c.cper), 1, 999);
  c.plen = constrain(p.getInt(("pl" + n).c_str(), c.plen), 8, 40); c.rmode = constrain(p.getInt(("rm" + n).c_str(), c.rmode), 0, 2);
  c.rlo = p.getInt(("rl" + n).c_str(), c.rlo); c.rhi = p.getInt(("rh" + n).c_str(), c.rhi);
  c.wname = p.getString(("wn" + n).c_str(), c.wname); c.wpass = p.getString(("wp" + n).c_str(), c.wpass);
}
// Takes whichever of button i's built-in settings were sent. The guest Wi-Fi password is only taken from the
// bridge's own page (secret = true), never from a backup file or another board.
void saveBtnArgs(int i, Preferences &p, bool secret) {
  BtnCfg &c = bcfg[i]; String n = String(i);
  auto has = [&](const char *k) { return web.hasArg(String(k) + n); };
  auto arg = [&](const char *k) { String v = web.arg(String(k) + n); v.trim(); return v; };
  if (has("dw")) { c.words = arg("dw").substring(0, 30); putBtnStr(p, "dw", i, c.words); }
  if (has("dd")) { c.days = constrain(arg("dd").toInt(), 0, 3650); putBtnInt(p, "dd", i, c.days); }
  if (has("cp")) { c.prefix = web.arg("cp" + n).substring(0, 20); putBtnStr(p, "cp", i, c.prefix); }
  if (has("cf")) { c.cfmt = constrain(arg("cf").toInt(), 0, 2); putBtnInt(p, "cf", i, c.cfmt); }
  if (has("cl")) { c.cper = constrain(arg("cl").toInt(), 1, 999); putBtnInt(p, "cl", i, c.cper); }
  if (has("cn")) { int v = counterParse(c, arg("cn")); if (v) { c.cnext = v; putBtnInt(p, "cn", i, v); } }
  if (has("pl")) { c.plen = constrain(arg("pl").toInt(), 8, 40); putBtnInt(p, "pl", i, c.plen); }
  if (has("rm")) { c.rmode = constrain(arg("rm").toInt(), 0, 2); putBtnInt(p, "rm", i, c.rmode); }
  if (has("rl")) { c.rlo = constrain(atoll(arg("rl").c_str()), -1000000000LL, 1000000000LL); putBtnInt(p, "rl", i, c.rlo); }
  if (has("rh")) { c.rhi = constrain(atoll(arg("rh").c_str()), -1000000000LL, 1000000000LL); putBtnInt(p, "rh", i, c.rhi); }
  if (has("wn")) { c.wname = web.arg("wn" + n).substring(0, 32); putBtnStr(p, "wn", i, c.wname); if (!c.wname.length()) { c.wpass = ""; putBtnStr(p, "wp", i, ""); } }
  if (secret && has("wp") && web.arg("wp" + n).length()) { c.wpass = web.arg("wp" + n).substring(0, 63); putBtnStr(p, "wp", i, c.wpass); }
}
// The same settings as URL arguments (for moving to another board) and as JSON (for backups); never the Wi-Fi password.
String btnCfgArgs(int i) {
  const BtnCfg &c = bcfg[i]; String n = String(i);
  return "&dw" + n + "=" + urlEnc(c.words) + "&dd" + n + "=" + String(c.days) + "&cp" + n + "=" + urlEnc(c.prefix) +
         "&cf" + n + "=" + String(c.cfmt) + "&cl" + n + "=" + String(c.cper) + "&cn" + n + "=" + urlEnc(counterText(c, c.cnext)) +
         "&pl" + n + "=" + String(c.plen) + "&rm" + n + "=" + String(c.rmode) + "&rl" + n + "=" + String(c.rlo) + "&rh" + n + "=" + String(c.rhi) +
         "&wn" + n + "=" + urlEnc(c.wname);
}
String btnCfgJson(int i) {
  const BtnCfg &c = bcfg[i];
  return "{\"dw\":\"" + jsonEsc(c.words) + "\",\"dd\":" + String(c.days) + ",\"cp\":\"" + jsonEsc(c.prefix) + "\",\"cf\":" + String(c.cfmt) +
         ",\"cl\":" + String(c.cper) + ",\"cn\":\"" + jsonEsc(counterText(c, c.cnext)) + "\",\"pl\":" + String(c.plen) + ",\"rm\":" + String(c.rmode) +
         ",\"rl\":" + String(c.rlo) + ",\"rh\":" + String(c.rhi) + ",\"wn\":\"" + jsonEsc(c.wname) + "\"}";
}
// The clock is only needed for date stamps, so it's only set (from internet time servers) while a button uses one.
void startClockIfNeeded() {
  static bool started = false;
  bool want = false;
  for (int i = 1; i <= FLIER_COUNT; i++) if (btnAct[i] == ACT_DATE || btnAct[i] == ACT_CHECK) want = true;
  if (want) { configTzTime(cfgTz.c_str(), "pool.ntp.org", "time.google.com"); started = true; }
  else if (started) { setenv("TZ", cfgTz.c_str(), 1); tzset(); }
}

// Called by the old board (/handover below). Saves everything and restarts as the old name.
void handleTakeover() {
  String nh = web.arg("host");
  if (!validHost(nh)) { web.send(400, "text/plain", "That isn't a board name."); return; }
  if (web.arg("lang") == "zpl" || web.arg("lang") == "tspl") cfgLang = web.arg("lang");
  cfgQueueUrl = web.arg("qurl"); cfgQueueToken = web.arg("qtok");
  saveSettings();
  Preferences p; p.begin("btl", false);
  for (int i = 1; i <= FLIER_COUNT; i++) {
    int a = web.arg("a" + String(i)).toInt();
    if (validAct(a)) { btnAct[i] = a; p.putInt(("a" + String(i)).c_str(), a); }
    if (web.hasArg("u" + String(i))) { String u = web.arg("u" + String(i)); u.trim(); if (u.length() && u.indexOf("://") < 0) u = "https://" + u; if (u.isEmpty() || validUrl(u)) { btnUrl[i] = u; p.putString(("u" + String(i)).c_str(), u); } }
    saveBtnArgs(i, p, false);
  }
  p.end();
  setHostPref(nh);
  logEvent("Took over the name " + nh + " and its settings from the board it replaces. Restarting as " + nh);
  web.send(200, "text/plain", "ok");
  restartSoon = true; restartAt = millis() + 8000;   // after the old board has restarted under its new name
}

// On the old board's page: "Move everything to that board". Sends this board's name and settings to the
// new board, then stops taking orders, renames itself and restarts.
void handleHandover() {
  String to = web.arg("to"); to.trim(); to.toLowerCase();
  bool okTo = to.length() > 0 && to.length() < 64;
  for (size_t i = 0; okTo && i < to.length(); i++) { char c = to[i]; okTo = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':'; }
  if (!okTo) { web.send(400, "text/plain", "Pick the new board first."); return; }
  String body = "host=" + urlEnc(hostName) + "&lang=" + urlEnc(cfgLang) + "&qurl=" + urlEnc(cfgQueueUrl) + "&qtok=" + urlEnc(cfgQueueToken);
  for (int i = 1; i <= FLIER_COUNT; i++) body += "&a" + String(i) + "=" + String(btnAct[i]) + "&u" + String(i) + "=" + urlEnc(btnUrl[i]) + btnCfgArgs(i);
  WiFiClient c; HTTPClient http; http.setTimeout(8000);
  int code = -1; String r;
  if (http.begin(c, "http://" + to + "/takeover")) {
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    code = http.POST(body); if (code > 0) r = http.getString(); http.end();
  }
  if (code != 200 || r != "ok") {
    web.send(502, "text/plain", code == 404 ? String("That board needs its firmware updated first (1.20 or newer). Nothing was renamed.")
                                           : code == 403 ? String("That board has a page password. Remove it on that board first (Settings), then try again. Nothing was renamed.")
                                           : "That board didn't take it (" + (code < 0 ? String("no answer") : String(code)) + "). Nothing was renamed.");
    return;
  }
  String given = hostName, mine = (hostName == factoryName) ? factoryName + "-old" : factoryName;
  cfgQueueUrl = ""; cfgQueueToken = ""; saveSettings();   // the new board takes the orders from now on
  setHostPref(mine);
  logEvent("Handed the name " + given + " and settings to " + to + ". This board is now " + mine + " and no longer takes orders");
  web.send(200, "text/plain", "ok:" + mine);
  restartSoon = true; restartAt = millis() + 1500;
}

// ---- settings in backup files. The queue token and Wi-Fi password are never sent out, so a backup
// holds the printer language, the queue address, the button setup and the board's name.
void handleSettingsJson() {
  String j = "{\"host\":\"" + hostName + "\",\"lang\":\"" + jsonEsc(cfgLang) + "\",\"qurl\":\"" + jsonEsc(cfgQueueUrl) +
             "\",\"token\":" + String(cfgQueueToken.length() ? "true" : "false") + ",\"buttons\":[";
  for (int i = 1; i <= FLIER_COUNT; i++) j += String(i > 1 ? "," : "") + String(btnAct[i]);
  j += "],\"links\":[";
  for (int i = 1; i <= FLIER_COUNT; i++) j += String(i > 1 ? "," : "") + "\"" + jsonEsc(btnUrl[i]) + "\"";
  j += "],\"extra\":[";
  for (int i = 1; i <= FLIER_COUNT; i++) j += String(i > 1 ? "," : "") + btnCfgJson(i);
  j += "],\"tz\":\"" + jsonEsc(cfgTz) + "\",\"dbl\":" + String(cfgDblReprint ? 1 : 0) + ",\"bootrows\":" + String(cfgBootRows ? 1 : 0) + "}";
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", j);
}
// Restoring a backup: applies whichever settings are sent. A new name takes effect after a restart.
void handleSettingsPut() {
  if (web.hasArg("lang") && (web.arg("lang") == "zpl" || web.arg("lang") == "tspl") && web.arg("lang") != cfgLang) setPrinterLang(web.arg("lang"), "restored backup");
  if (web.hasArg("qurl")) { String q = web.arg("qurl"); q.trim(); if (q != cfgQueueUrl) { cfgQueueUrl = q; } }
  saveSettings();
  Preferences p; p.begin("btl", false);
  for (int i = 1; i <= FLIER_COUNT; i++) {
    if (!web.hasArg("a" + String(i))) continue;
    int a = web.arg("a" + String(i)).toInt();
    if (validAct(a)) { btnAct[i] = a; p.putInt(("a" + String(i)).c_str(), a); }
    if (web.hasArg("u" + String(i))) { String u = web.arg("u" + String(i)); u.trim(); if (u.length() && u.indexOf("://") < 0) u = "https://" + u; if (u.isEmpty() || validUrl(u)) { btnUrl[i] = u; p.putString(("u" + String(i)).c_str(), u); } }
    saveBtnArgs(i, p, false);
  }
  if (web.hasArg("tz") && web.arg("tz").length() && web.arg("tz").length() < 60) { cfgTz = web.arg("tz"); p.putString("tz", cfgTz); }
  if (web.hasArg("dbl")) { cfgDblReprint = web.arg("dbl") != "0"; p.putBool("dbl", cfgDblReprint); }
  if (web.hasArg("bootrows")) { cfgBootRows = web.arg("bootrows") != "0"; p.putBool("bootrows", cfgBootRows); }
  p.end();
  bool rename = false;
  if (web.hasArg("host")) {
    String nh = web.arg("host");
    if (!validHost(nh)) { web.send(400, "text/plain", "That isn't a board name."); return; }
    if (nh != hostName) { setHostPref(nh); rename = true; logEvent("Board name set to " + nh + " from a backup. Restarting"); }
  }
  logEvent("Settings loaded from a backup");
  web.send(200, "text/plain", rename ? "restart" : "ok");
  if (rename) { restartSoon = true; restartAt = millis() + 1500; }
}

// Other BTL bridges on this network, found by their .local names.
void handleBoards() {
  String j = "[";
  int k = setupMode ? 0 : MDNS.queryService("http", "tcp");
  for (int i = 0; i < k; i++) {
    String h = MDNS.hostname(i);
    if (!h.startsWith(BRIDGE_NAME) || h == hostName || h.startsWith(hostName + ".")) continue;   // not "-old" boards
    j += String(j.length() > 1 ? "," : "") + "{\"name\":\"" + jsonEsc(h) + "\",\"ip\":\"" + MDNS.address(i).toString() + "\"}";
  }
  j += "]";
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", j);
}

// A row's Print button on the page: does what pressing that wired button once does (built-in actions,
// web link, reprint), so they can be tried without wiring a button.
void handlePress() {
  int k = web.arg("k").toInt();
  if (k < 1 || k > FLIER_COUNT) { web.send(400, "text/plain", "no such button"); return; }
  int a = btnAct[k];
  if (a == ACT_REPRINT) reprintPending = min(reprintPending + 1, MAX_CLICKS);
  else if (a >= ACT_LINK) { if (!linkPending) { linkPending = k; linkCopies = 1; } }
  else { web.send(400, "text/plain", "this row prints a flier: use its own Print button"); return; }
  logNote(("Page: Print pressed for button " + String(k)).c_str());
  web.send(200, "text/plain", "ok");
}

void handleButtons() {
  Preferences p; p.begin("btl", false);
  for (int i = 1; i <= FLIER_COUNT; i++) {
    int a = web.arg("a" + String(i)).toInt();
    if (validAct(a)) { btnAct[i] = a; p.putInt(("a" + String(i)).c_str(), a); }
    if (web.hasArg("u" + String(i))) { String u = web.arg("u" + String(i)); u.trim(); if (u.length() && u.indexOf("://") < 0) u = "https://" + u; if (u.isEmpty() || validUrl(u)) { btnUrl[i] = u; p.putString(("u" + String(i)).c_str(), u); } }
    saveBtnArgs(i, p, true);
  }
  if (web.hasArg("tz") && web.arg("tz").length() && web.arg("tz").length() < 60) { cfgTz = web.arg("tz"); p.putString("tz", cfgTz); }
  if (web.hasArg("dblf")) { cfgDblReprint = web.hasArg("dbl"); p.putBool("dbl", cfgDblReprint); cfgBootRows = web.hasArg("bootrows"); p.putBool("bootrows", cfgBootRows); }
  int r = web.arg("creset").toInt();
  if (r >= 1 && r <= FLIER_COUNT) { bcfg[r].cnext = 1; putBtnInt(p, "cn", r, 1); logEvent("Button " + String(r) + "'s counter starts over at " + counterText(bcfg[r], 1)); }
  p.end();
  startClockIfNeeded();
  logEvent("Saved what the extra buttons do");
  web.sendHeader("Location", "/");
  web.send(303);
}

// Live state of every button pin, for the "Button test" card: 1 = pressed (pin pulled to GND).
void handlePins() {
  String j = "{\"boot\":" + String(digitalRead(0) == LOW ? 1 : 0) + ",\"keys\":[";
  for (int i = 0; i < FLIER_COUNT; i++) j += String(i ? "," : "") + String(digitalRead(flierPins[i]) == LOW ? 1 : 0);
  j += "],\"pins\":[";
  for (int i = 0; i < FLIER_COUNT; i++) j += String(i ? "," : "") + String(flierPins[i]);
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", j + "]}");
}

// Plain text made for pasting into a bug report.
void handleLog() {
  String t = "BTL Print Bridge log\n";
  t += "Version: " FIRMWARE_VERSION "\n";
  t += "Running for: " + upTime(millis()) + "\n";
  t += String("Last restart: ") + restartReason() + "\n";
  char ids[12]; snprintf(ids, sizeof ids, "%04x:%04x", usbVid, usbPid);
  t += "Printer: " + (printerReady ? (printerModel.length() && printerName.indexOf(printerModel) < 0 ? printerName + " / " + printerModel : printerName) + (printerName.indexOf("(USB ") < 0 ? String(" (USB ") + ids + ")" : String("")) : String("not connected")) + "\n";
  t += "Wi-Fi: " + (setupMode ? String("setup mode") : WiFi.status() == WL_CONNECTED ? "connected, signal " + String(WiFi.RSSI()) + " dBm" : String("NOT connected")) + "\n";
  t += "Queue: " + (cfgQueueUrl.length() ? "on, " + cfgLang : String("off")) + "\n";
  t += "Jobs printed: " + String(jobsPrinted) + "\n";
  t += "Memory free: " + String(ESP.getFreeHeap() / 1024) + " KB (lowest " + String(ESP.getMinFreeHeap() / 1024) + " KB)\n";
  t += "Storage: " + (fsReady ? String(FFat.freeBytes() / 1024) + " KB free of " + String(FFat.totalBytes() / 1024) + " KB" : String("not available")) + "\n";
  t += "Fliers:";
  for (int n = 1; n <= FLIER_COUNT; n++) { size_t z = flierSize(n); t += " " + String(n) + "=" + (z ? String(z / 1024 + 1) + "KB" : String("empty")); }
  if (prevLog.length()) t += "\n\nSaved from before the last restart or unplug (newest last):\n" + prevLog;
  t += "\n\nTime since start, then what happened (newest last):\n";
  static char line[LOG_CHARS]; uint32_t at = 0;
  for (uint16_t i = 0;; i++) {
    portENTER_CRITICAL(&logMux);
    bool more = i < logCount;
    if (more) { uint16_t k = (logNext + LOG_LINES - logCount + i) % LOG_LINES; memcpy(line, logText[k], LOG_CHARS); at = logAt[k]; }
    portEXIT_CRITICAL(&logMux);
    if (!more) break;
    t += upTime(at) + "  " + line + "\n";
  }
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "text/plain; charset=utf-8", t);
}

// The whole saved log (older file first), for a bug report.
void handleLogFile() {
  web.sendHeader("Cache-Control", "no-store");
  web.sendHeader("Content-Disposition", "attachment; filename=\"" + hostName + "-log.txt\"");
  web.setContentLength(CONTENT_LENGTH_UNKNOWN);
  web.send(200, "text/plain; charset=utf-8", "");
  serviceLogFile(true);
  web.sendContent("BTL Print Bridge saved log, version " FIRMWARE_VERSION ". Each \"Started\" line is a restart; times count from that start.\n\n");
  static uint8_t buf[1024];
  for (const char *path : {LOG_OLD, LOG_FILE}) {
    if (!fsReady) break;
    File f = FFat.open(path, "r");
    if (!f) continue;
    size_t n;
    while ((n = f.read(buf, sizeof buf)) > 0) web.sendContent((const char *)buf, n);
    f.close();
  }
  web.sendContent("");
}

// Saved fliers: instant feedback. "Save next print here" is sent in the background so the page
// doesn't reload (that took a few seconds and lost your place); the note under that flier says what
// to do next, and the page reloads by itself once the flier is saved. Other flier buttons show
// "Working..." straight away and come back to the same flier.
#define WAIT_NOTE "Waiting: print the flier from your computer to this printer now. It will be saved here instead of printed."
const char FLIER_JS[] PROGMEM = R"HTML(<script>(function(){
document.querySelectorAll('form.fl .fls').forEach(function(b){b.onclick=function(){var x=b.closest('form').querySelector('.flx');x.hidden=!x.hidden;b.setAttribute('aria-expanded',!x.hidden)}});var W=')HTML" WAIT_NOTE R"HTML(',poll=0;
function watch(){if(poll)return;poll=setInterval(function(){fetch('/status').then(function(r){return r.text()}).then(function(t){
if(t.indexOf('Waiting for your next print')<0){clearInterval(poll);poll=0;location.reload()}}).catch(function(){})},2000)}
document.querySelectorAll('form.fl').forEach(function(f){f.addEventListener('submit',function(e){var b=e.submitter;if(!b)return;
var d=new FormData(f);d.append(b.name,b.value);
if(b.value=='save'){e.preventDefault();b.disabled=true;b.textContent='Saving...';
fetch('/flier',{method:'POST',body:new URLSearchParams(d),redirect:'manual'}).then(function(r){if(r.status==403){b.disabled=false;b.textContent='Save next print here';alert('This bridge has a page password: unlock it at the top of the page first.');return}
document.querySelectorAll('form.fl small[id^=fw]').forEach(function(s){s.textContent=''});
document.querySelectorAll('form.fl .sv').forEach(function(x){x.textContent='Save next print here';x.disabled=false});
b.textContent='Waiting for your print';b.disabled=true;document.getElementById('fw'+f.n.value).textContent=W;watch()})
.catch(function(){b.disabled=false;b.textContent='Save next print here';alert('Could not reach the bridge. Try again.')});return}
setTimeout(function(){b.disabled=true;b.textContent='Working...'},0)})});
if(document.querySelector('form.fl small[id^=fw]:not(:empty)'))watch()})()</script>)HTML";

void handleRoot() {
  // The page is sent in pieces as it's built. Sent whole in one go (about 100 KB by 1.29.0), it reached the
  // browser with a stretch missing, and on one board that took the page's styles with it.
  web.sendHeader("Cache-Control", "no-store");
  web.setContentLength(CONTENT_LENGTH_UNKNOWN);
  web.send(200, "text/html", "");
  String h = FPSTR(PAGE_HEAD);
  h.reserve(12000);
  auto flush = [&]() { if (h.length()) { web.sendContent(h); h = ""; } };
  // the printer's name first, so tabs and bookmarks of several bridges tell apart ("RP421A bridge (btl-printer-68c8)")
  if (!setupMode) h.replace("<title>BTL Print Bridge</title>", "<title>" + (printerModel.length() ? htmlEsc(printerModel) + " bridge" : String("BTL Print Bridge")) + " (" + hostName + ")</title>");
  flush();
  h += "<div class=card id=st>" + statusHtml() + "</div>"
       "<script>setInterval(()=>fetch('/status',{signal:AbortSignal.timeout(4000)}).then(r=>r.text()).then(t=>document.getElementById('st').innerHTML=t).catch(()=>{document.getElementById('st').innerHTML='<b class=bad>Can\\'t reach this board.</b><br><small>Is it unplugged, restarting or off the Wi-Fi? This updates by itself when it\\'s back.</small>'}),3000)</script>";
  if (pwSet() && !setupMode) {
    if (!pwAuthed())
      h += "<div class=card title=\"Optional. Anyone on your network can still open this page, see the status and print. Changing settings, buttons, fliers or the firmware asks for this password once per browser, and that browser stays unlocked for a year. Forgot it? In the first minute after plugging the board in, hold BOOT for 15 seconds (the light flashes green). It does not stop someone on the same Wi-Fi from printing to the printer directly: put customers on a guest network for that.\"><b>Changes are locked</b> <small>You can print and look around. To change settings, buttons or fliers, enter the page password "
           "(this browser then stays unlocked for a year).</small>" + String(web.arg("pw") == "bad" ? "<br><small class=bad>That password didn't match.</small>" : "") +
           "<form method=post action=/unlock style=\"display:flex;gap:8px;align-items:center;margin-top:8px\"><input name=pw type=password autocomplete=current-password style=\"flex:1;margin:0\" aria-label=\"Page password\">"
           "<button style=margin:0>Unlock</button></form></div>";
    else
      h += "<p style=\"margin:-4px 4px 12px\"><small>Unlocked in this browser (this bridge has a page password). <a href=\"/lock\">Lock this browser</a></small></p>";
  }
  if (!setupMode) {
    String ip = WiFi.localIP().toString();
    h += "<p style=\"margin:-4px 4px 12px\"><small><b>Bookmark this page</b> (Ctrl+D; on a phone, Share &rarr; Add to Home Screen). "
         "Its address never changes: <a href=\"http://" + hostName + ".local/\">" + hostName + ".local</a>. "
         "If that doesn't open on a device (some Android phones), use <a href=\"http://" + ip + "/\">" + ip + "</a>, which can change if your router restarts.</small></p>";
  }
  if (!setupMode && langAsk && printerReady)
    h += "<div class=card style=\"border-color:#f5a623\"><b>New printer: which language does it speak?</b><br>"
         "<small>Label printers speak <b>ZPL</b> or <b>TSPL</b>. Sent the wrong one, they quietly print nothing. "
         "It's set to <b>" + String(cfgLang == "tspl" ? "TSPL" : "ZPL") + "</b> for now. Print both tests, then tap the one that came out. "
         "The bridge remembers it for this printer.</small><br>"
         "<form method=post action=/test style=\"display:inline\"><button>Print ZPL test</button></form> "
         "<form method=post action=/test-tspl style=\"display:inline\"><button>Print TSPL test</button></form><br>"
         "<small>Which one printed? <a href=\"/set-lang?l=zpl&back=1\">ZPL</a> &middot; <a href=\"/set-lang?l=tspl&back=1\">TSPL</a></small></div>";
  if (!setupMode && shareAsk && printerReady && !langAsk) {
    char ids[12]; snprintf(ids, sizeof ids, "%04x:%04x", usbVid, usbPid);
    String lang = cfgLang == "tspl" ? "TSPL" : "ZPL";
    String who = printerModel.length() ? htmlEsc(printerModel) : String("this printer");
    // Hidden until the install site says where reports go (version.json "reports"), so nothing shows before that's set up
    h += "<div class=card id=share style=\"display:none;border-color:#4caf50\"><b>Thanks! Help others with " + who + "?</b><br>"
         "<small>Share that it speaks <b>" + lang + "</b>, so other people's bridges set it up by themselves. "
         "This sends only the printer's name, its USB ID (" + String(ids) + "), the language and this bridge's version. "
         "No account, nothing about you or your labels.</small><br>"
         "<button type=button id=shareb>Share</button> <a href=\"/share-done?s=0\">No thanks</a> <small id=sharem></small></div>"
         "<script>(function(){var R='',d={vid:'" + String(ids).substring(0, 4) + "',pid:'" + String(ids).substring(5) + "',lang:'" + cfgLang +
         "',name:" + jsStr(printerModel) + ",fw:'" FIRMWARE_VERSION "'};"
         "fetch('https://btltech1.github.io/esp32-label-printer-bridge/version.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){"
         "if(!j.reports)return;R=j.reports.replace(/\\/$/,'');document.getElementById('share').style.display=''}).catch(function(){});"
         "document.getElementById('shareb').onclick=function(){var m=document.getElementById('sharem');this.disabled=true;m.textContent='Sending...';"
         "fetch(R+'/report',{method:'POST',headers:{'Content-Type':'text/plain'},body:JSON.stringify(d)}).then(function(r){if(!r.ok)throw r.status;"
         "m.textContent='Sent, thank you!';setTimeout(function(){location='/share-done?s=1'},1500)}).catch(function(){m.textContent='Couldn\\'t send it (no internet?). Try again later.';"
         "document.getElementById('shareb').disabled=false})}})()</script>";
  }
  // Firmware card right under the status, so a waiting update is the first thing you see
  if (!setupMode) { String fw = FPSTR(FW_TOOL); fw.replace("%VER%", FIRMWARE_VERSION); h += fw; }
  if (!setupMode) {
    String ip = WiFi.localIP().toString();
    String cmd = "irm http://" + ip + "/windows.ps1 | iex";
    h += "<div class=card><b>Set up your PC to print to this label printer over Wi-Fi</b> <small>(one time, about 1 minute)</small><ol style=\"padding-left:20px;margin:8px 0\">"
         "<li>Right-click the <b>Start</b> button &rarr; <b>Terminal (Admin)</b> and click Yes.</li>"
         "<li>Copy this line, paste it into that window, and press Enter:<br>"
         "<input id=cmd readonly value=\"" + cmd + "\" onclick=\"this.select()\" style=\"font-family:monospace;margin-top:6px\">"
         "<button type=button onclick=\"var c=document.getElementById('cmd');c.select();document.execCommand('copy');this.textContent='Copied!'\">Copy</button></li>"
         "<li>Press Enter to use the driver it found (or pick yours from the list), set your label size, done.</li></ol>"
         "<small>Your printer's driver must be installed first (plug the printer into the PC by USB once, or use the maker's installer).<br>"
         "Mac: System Settings &rarr; Printers &amp; Scanners &rarr; Add Printer &rarr; IP. Address <code>" + ip +
         "</code>, protocol <b>HP Jetdirect &ndash; Socket</b> (that's just Apple's name for plain network printing; it works with any brand), then choose your printer's driver.</small></div>";
    // Folded away once this printer's language is known (confirmed, remembered or a known model); the orange
    // "new printer" card at the top already has these buttons for a printer it doesn't know yet.
    bool langKnown = printerReady && !langAsk;
    if (!(langAsk && printerReady))
    h += String(langKnown ? "<div class=card><details><summary><b>Test print</b> <small>(this printer uses " + String(cfgLang == "tspl" ? "TSPL" : "ZPL") +
                            ": open to test again or change)</small></summary>" : "<div class=card><b>Test print</b><br>") + "<small>Label printers speak different languages. Try ZPL first; if nothing comes out or it prints gibberish, try TSPL. "
         "If neither works, that's OK: add the bridge to your computer (above) and print a test page with your printer's own driver. "
         "If the printer stops printing after a test, turn it off and on.</small><br>"
         "<form method=post action=/test style=\"display:inline\"><button>Print ZPL test</button></form> "
         "<form method=post action=/test-tspl style=\"display:inline\"><button>Print TSPL test</button></form>"
         "<br><small>Now using <b>" + String(cfgLang == "tspl" ? "TSPL" : "ZPL") + "</b>. Which test came out right? "
         "<a href=\"/set-lang?l=zpl&back=1\">ZPL</a> &middot; <a href=\"/set-lang?l=tspl&back=1\">TSPL</a> "
         "(the bridge remembers it for this printer)</small>" + String(langKnown ? "</details>" : "") + "</div>";
    // One label size for every label the bridge draws itself: voice labels and the text / QR buttons.
    h += "<div class=card id=lsize><b>Label size</b> <small>for voice labels and the password, dice, date, counter, Wi-Fi QR and web-link buttons</small>"
         "<div style=\"display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-top:8px\"><input id=lw type=number step=0.25 min=0.5 max=4 value=" + String(cfgVoiceW, 2) + " style=\"width:80px;margin:0\" aria-label=\"Label width in inches\">"
         "&times;<input id=lh type=number step=0.25 min=0.5 max=12 value=" + String(cfgVoiceH, 2) + " style=\"width:80px;margin:0\" aria-label=\"Label height in inches\"><small>inches (width &times; length)</small><small id=ls class=ok></small></div>"
         "<label style=\"display:flex;gap:8px;align-items:center;margin-top:8px;font-weight:400\"><input type=checkbox id=lf style=\"width:auto;margin:0\"" + String(cfgVoiceFlip ? " checked" : "") + "><small>Turn labels 180&deg; (if they come out upside down)</small></label>"
         "<small>Saved flier and Print a file labels keep their own size.</small>"
         "<script>(function(){var g=function(i){return document.getElementById(i)};function sv(q){fetch('/voice-set?'+q).then(function(r){g('ls').textContent=r.ok?'saved':'not saved'}).catch(function(){g('ls').textContent='not saved'})}"
         "g('lw').onchange=g('lh').onchange=function(){sv('w='+g('lw').value+'&h='+g('lh').value)};g('lf').onchange=function(){sv('flip='+(g('lf').checked?1:0))}})()</script></div>";
    if (earPaired || earSeen)
      h += "<div class=card><b>Voice labels</b> <small>" + String(earListening ? "listening..." : earActive() ? "ear board connected" : "ear board paired") +
           (earSummary().length() ? " (" + htmlEsc(earSummary()) + ")" : String("")) +
           ". Hold its record key (or BOOT), say the label, let go. <a href=/voice>Voice page</a></small></div>";
    else   // always findable: pairing an ear starts on the voice page
      h += "<div class=card><b>Voice labels</b> <small>Say a label and it prints, with a BTL Ear board. "
           "<a href=/voice>Voice page</a> (pair an ear there) &middot; <a href=\"https://btltech1.github.io/btl-ear/\" target=_blank>make an ear</a></small></div>";
    flush(); web.sendContent_P(TEXT_TOOL);
    // Fliers and buttons in one card (1.30.0): one row per wired button. A button set to a flier shows that flier's
    // Print and options right under it; fliers no button uses are listed at the bottom (the BOOT button's clicks
    // still print them). The button settings belong to the empty form "bf" (form= attribute), so the flier forms can
    // sit inside the rows without forms inside forms.
    h += "<div class=card><b>Fliers and buttons</b><details><summary><small>How this works</small></summary><ul class=hlp>"
         "<li><b>Fliers</b> are labels saved on the board. To save one, open its options and click <b>Save next print here</b>, then print it from your computer "
         "to this printer within " + String(CAPTURE_MINUTES) + " minutes (it's stored instead of printed). Or use <b>Load a file here</b>.</li>"
         "<li><b>The board's BOOT button:</b> click it 1 to " + String(FLIER_COUNT) + " times quickly for row 1 to " + String(FLIER_COUNT) + " below (each row starts out as its own flier). "
         "Hold the last click for 2 seconds for that row's batch; press again to stop.</li>"
         "<li><b>Extra buttons</b> (optional): wire a push button between the pin shown and <b>GND</b> (no resistors needed), then pick what it does below.</li>"
         "<li><b>A button set to a flier:</b> click 3 times for 3 copies (up to " + String(MAX_CLICKS) + "), hold 2 seconds for the batch, press any button to stop. "
         "The light flashes white for each click it counts.</li>"
         "<li><b>More than 7 keys</b>, like a 16-key pad? <a href=\"https://github.com/BTLtech1/esp32-label-printer-bridge/issues/new\" target=_blank rel=noopener>Post a request on GitHub</a> "
         "with how many keys you want, and I'll try to add it to the firmware when I can.</li></ul></details>";
    if (!fsReady) h += "<p class=bad>Storage isn't available on this board.</p>";
    h += "<form id=bf method=post action=/buttons></form>";
    flush();
    for (int i = 1; i <= FLIER_COUNT; i++) {
      h += "<div class=brow><div class=flr style=\"margin-top:10px\"><small class=fll>Button " + String(i) + " <small>(GPIO " + String(flierPins[i - 1]) + ")</small>"
           "<span class=bootlab" + String(cfgBootRows ? "" : " hidden") + "><br>BOOT &times;" + String(i) + "</span></small>"
           "<select name=a" + String(i) + " style=\"flex:1;min-width:180px;padding:10px;border:1px solid #ccc;border-radius:8px;font:inherit\" aria-label=\"What button " + String(i) + " does\">";
      for (int k = 1; k <= FLIER_COUNT; k++)
        h += "<option value=" + String(k) + (btnAct[i] == k ? " selected" : "") + ">Print " + (flierName[k].length() ? "Flier " + String(k) + ": " + htmlEsc(flierName[k]) : "Flier " + String(k)) + "</option>";
      h += "<option value=" + String(ACT_REPRINT) + (btnAct[i] == ACT_REPRINT ? " selected" : "") + ">Reprint the last label</option>"
           "<option value=" + String(ACT_STOP) + (btnAct[i] == ACT_STOP ? " selected" : "") + ">Stop printing</option>"
           "<option value=" + String(ACT_LINK) + (btnAct[i] == ACT_LINK ? " selected" : "") + ">Print text from a web link (custom scripts)</option>"
           "<option value=" + String(ACT_PASS) + (btnAct[i] == ACT_PASS ? " selected" : "") + ">Print a random password</option>"
           "<option value=" + String(ACT_RANDOM) + (btnAct[i] == ACT_RANDOM ? " selected" : "") + ">Roll dice, flip a coin or pick a number</option>"
           "<option value=" + String(ACT_DATE) + (btnAct[i] == ACT_DATE ? " selected" : "") + ">Print today's date (opened / use by)</option>"
           "<option value=" + String(ACT_COUNT) + (btnAct[i] == ACT_COUNT ? " selected" : "") + ">Count up: 1, 2, 3 or A, B, C</option>"
           "<option value=" + String(ACT_WIFIQR) + (btnAct[i] == ACT_WIFIQR ? " selected" : "") + ">Print a Wi-Fi QR code for guests</option>"
           "<option value=" + String(ACT_CHECK) + (btnAct[i] == ACT_CHECK ? " selected" : "") + ">Check that order labels are connected</option></select>"
           "<small class=ok id=bs" + String(i) + "></small></div><div class=fhere></div>";
      const BtnCfg &c = bcfg[i]; String I = String(i);
      auto box = [&](int act, const String &inner) {   // that action's settings, then a Print button that works like pressing the button
        return "<div class=bx data-a=" + String(act) + " style=\"display:" + String(btnAct[i] == act ? "flex" : "none") + "\">" + inner +
               "<button type=button class=bp data-k=" + String(i) + " style=\"margin:0 0 0 auto\">Print</button></div>";
      };
      auto num = [&](const char *name, int v, int w, const char *lab) {
        return "<input name=" + String(name) + I + " type=number value=" + String(v) + " style=\"width:" + String(w) + "px;margin:0\" aria-label=\"" + String(lab) + "\">";
      };
      auto sel = [&](const char *name, int v, std::initializer_list<const char *> opts) {
        String o = "<select name=" + String(name) + I + " style=\"padding:8px;border:1px solid #ccc;border-radius:8px;font:inherit\">"; int k = 0;
        for (const char *t : opts) { o += "<option value=" + String(k) + (v == k ? " selected" : "") + ">" + t + "</option>"; k++; }
        return o + "</select>";
      };
      String ssidNote = cfgSsid.length() ? "this bridge's Wi-Fi: " + htmlEsc(cfgSsid) : String("this bridge's Wi-Fi");
      h += box(ACT_LINK, "<input name=u" + I + " type=text inputmode=url autocomplete=off value=\"" + htmlEsc(btnUrl[i]) + "\" placeholder=\"https://... (a page that answers in plain text)\""
                         " title=\"" LINK_TIP "\" aria-label=\"Web link for button " + I + "\" style=\"flex:1;margin:0\">")
         + box(ACT_REPRINT, "<small>Prints the last label sent from a computer, this page or the order queue.</small>")
         + box(ACT_CHECK, "<small>Asks your order queue right now and prints the answer: connected or not, and whether any labels are waiting.</small>")
         + box(ACT_PASS, "<span class=fg><small>Length</small>" + num("pl", c.plen, 70, "Password length") + "<small>characters</small></span>")
         + box(ACT_RANDOM, sel("rm", c.rmode, {"Dice (1 to 6)", "Coin flip", "A number from..."}) +
                           "<span class=\"fg rng\" style=\"display:" + String(c.rmode == 2 ? "inline-flex" : "none") + "\">" +
                           num("rl", c.rlo, 120, "Lowest number") + "<small>to</small>" + num("rh", c.rhi, 120, "Highest number") + "</span>")
         + box(ACT_DATE, "<span class=fg><small>Words</small><input name=dw" + I + " maxlength=30 value=\"" + htmlEsc(c.words) + "\" placeholder=\"Opened\" style=\"width:130px;margin:0\" aria-label=\"Words before the date\"></span>"
                         "<span class=fg><small>Use by in</small>" + num("dd", c.days, 70, "Days until use by (0 = no use-by line)") + "<small>days (0 = none)</small></span>")
         + box(ACT_COUNT, "<span class=fg><small>Style</small>" + sel("cf", c.cfmt, {"Numbers: 1, 2, 3", "Letters: A ... Z, AA, AB", "Letter + number: A1, A2"}) + "</span>"
                          "<span class=fg><small>Per letter</small>" + num("cl", c.cper, 70, "Numbers per letter") + "</span>"
                          "<span class=fg><small>Prefix</small><input name=cp" + I + " maxlength=20 value=\"" + htmlEsc(c.prefix) + "\" placeholder=\"e.g. BIN \" style=\"width:100px;margin:0\" aria-label=\"Text before the number\"></span>"
                          "<span class=fg><small>Next</small><input name=cn" + I + " value=\"" + htmlEsc(counterText(c, c.cnext)) + "\" style=\"width:80px;margin:0\" aria-label=\"Next value\"></span>"
                          "<button name=creset value=" + I + " style=\"margin:0;background:#666\">Start over</button>")
         + box(ACT_WIFIQR, "<span class=\"fg wide\"><small>Network</small><input name=wn" + I + " maxlength=32 value=\"" + htmlEsc(c.wname) + "\" placeholder=\"(" + ssidNote + ")\" style=\"flex:1;min-width:0;margin:0\" aria-label=\"Guest network name\"></span>"
                           "<span class=fg><small>Password</small><input name=wp" + I + " type=password maxlength=63 placeholder=\"" + String(!c.wname.length() ? "(uses this bridge's password)" : c.wpass.length() ? "(unchanged)" : "") + "\" style=\"width:150px;margin:0\" aria-label=\"Guest network password\"></span>");
      h += "</div>";
      h.replace("<input name=", "<input form=bf name="); h.replace("<select name=", "<select form=bf name="); h.replace("<button name=creset", "<button form=bf name=creset");
      flush();
    }
    // Fliers no button is set to (moved into the rows by the script below)
    h += "<div id=flpool style=\"margin-top:14px\"><div id=flph><b>Other fliers</b> <small class=bon>(no row is set to these, so no button prints them; set a row above to one to use it)</small><small class=boff>(no button is set to these; the board's BOOT button still prints them by its clicks)</small></div>";
    if (!fsReady) h += "<p class=bad>Storage isn't available on this board.</p>";
    flush();
    for (int n = 1; n <= FLIER_COUNT; n++) {
      size_t z = flierSize(n);
      String dis = z ? "" : " disabled";
      bool waiting = captureSlot == n && millis() < captureUntil;
      // One row per flier, like the Extra buttons list: click the name box to open that flier's options
      h += "<form method=post action=/flier class=fl id=f" + String(n) + "><input type=hidden name=n value=" + String(n) + ">"
           "<div class=flr><small class=fll>Flier " + String(n) + "</small>"
           "<button type=button class=fls aria-expanded=" + String(waiting ? "true" : "false") + " title=\"" + htmlEsc(z ? flierLabel(n) : String("Empty: click to set it up")) + "\"><span class=flt>" +
           (z ? htmlEsc(flierLabel(n)) + " <small>(" + String(z / 1024 + 1) + " KB)</small>" : String("<small>empty, click to set up</small>")) + "</span>"
           "<span class=flo>" + String(z ? "Flier " : "Set up Flier ") + String(n) + (z ? " options <small>(" + String(z / 1024 + 1) + " KB)</small>" : String("")) + "</span></button>"
           "<input name=copies type=number min=1 max=999 value=1 style=\"width:64px;margin:0\"" + dis + " aria-label=\"Copies of flier " + String(n) + " to print now\">"
           "<button name=do value=print style=margin:0" + dis + ">Print</button></div>"
           "<div class=flx" + String(waiting ? "" : " hidden") + ">"
           "<div style=\"display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-top:8px\"><small>Batch (hold the last click):</small>"
           "<input name=batch type=number min=1 max=999 value=" + String(flierBatch[n]) + " style=\"width:80px\" aria-label=\"Copies when you hold the button\">"
           "<small>copies</small><button name=do value=rename style=\"margin:0;background:#666\">Save</button></div>"
           "<label>Name</label><input name=name maxlength=30 placeholder=\"e.g. Menu\" value=\"" + htmlEsc(flierName[n]) + "\">"
           "<button name=do value=rename style=\"background:#666\">Save name</button> "
           "<button name=do value=save class=sv style=\"background:#2563c9\">Save next print here</button> "
           "<button type=button class=lf data-n=" + String(n) + " style=\"background:#2563c9\">Load a file here</button> "
           "<button name=do value=delete style=\"background:#999\"" + dis + ">Delete flier</button>"
           "<div style=\"display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-top:8px\"><small>Move to:</small>"
           "<select name=to style=\"padding:10px;border:1px solid #ccc;border-radius:8px;font:inherit\"" + dis + " aria-label=\"Slot to move this flier to\">" + moveOptions(n) + "</select>"
           "<button name=do value=move style=\"margin:0;background:#666\"" + dis + ">Move</button></div></div>"
           "<small class=ok id=fw" + String(n) + ">" + (waiting ? String(WAIT_NOTE) : String("")) + "</small></form>";
      flush();
    }
    h += "</div>";
    flush(); web.sendContent_P(FLIER_JS);
    {
      static const char *TZ[][2] = {{"HST10", "Hawaii"}, {"AKST9AKDT,M3.2.0,M11.1.0", "Alaska"}, {"PST8PDT,M3.2.0,M11.1.0", "Pacific (US, Canada)"},
                                    {"MST7MDT,M3.2.0,M11.1.0", "Mountain (US, Canada)"}, {"MST7", "Arizona"}, {"CST6CDT,M3.2.0,M11.1.0", "Central (US, Canada)"},
                                    {"CST6", "Mexico City"}, {"EST5EDT,M3.2.0,M11.1.0", "Eastern (US, Canada)"}, {"AST4", "Puerto Rico"},
                                    {"AST4ADT,M3.2.0,M11.1.0", "Atlantic (Canada)"}, {"NST3:30NDT,M3.2.0,M11.1.0", "Newfoundland"}, {"<-03>3", "Brazil (Sao Paulo)"},
                                    {"GMT0BST,M3.5.0/1,M10.5.0", "UK, Ireland"}, {"WET0WEST,M3.5.0/1,M10.5.0", "Portugal"}, {"CET-1CEST,M3.5.0,M10.5.0/3", "Central Europe"},
                                    {"EET-2EEST,M3.5.0/3,M10.5.0/4", "Eastern Europe"}, {"SAST-2", "South Africa"}, {"MSK-3", "Moscow"}, {"<+04>-4", "Dubai"},
                                    {"IST-5:30", "India"}, {"CST-8", "China, Singapore, Philippines"}, {"JST-9", "Japan, Korea"}, {"AWST-8", "Perth"},
                                    {"ACST-9:30ACDT,M10.1.0,M4.1.0/3", "Adelaide"}, {"AEST-10", "Brisbane"}, {"AEST-10AEDT,M10.1.0,M4.1.0/3", "Sydney, Melbourne"},
                                    {"NZST-12NZDT,M9.5.0,M4.1.0/3", "New Zealand"}, {"UTC0", "UTC"}};
      h += "<div id=tzrow style=\"display:none;gap:8px;align-items:center;flex-wrap:wrap;margin-top:10px\"><small>Time zone for date stamps</small><select form=bf name=tz style=\"padding:8px;border:1px solid #ccc;border-radius:8px;font:inherit\">";
      for (auto &z : TZ) h += "<option value=\"" + String(z[0]) + "\"" + (cfgTz == z[0] ? " selected" : "") + ">" + z[1] + "</option>";
      h += "</select></div>";
    }
    h += "<label style=\"display:flex;gap:8px;align-items:center;margin-top:10px;font-weight:400\"><input form=bf type=checkbox name=bootrows id=bootrows value=1" + String(cfgBootRows ? " checked" : "") +
         " style=\"width:auto;margin:0\"><small>The board's BOOT button follows these rows: click it 4 times to do what Button 4 does. Off: its clicks always pick Flier 1 to " + String(FLIER_COUNT) + ".</small></label>";
    h += "<input form=bf type=hidden name=dblf value=1><label style=\"display:flex;gap:8px;align-items:center;margin-top:10px;font-weight:400\"><input form=bf type=checkbox name=dbl value=1" + String(cfgDblReprint ? " checked" : "") +
         " style=\"width:auto;margin:0\"><small>Double-click prints the last label again (password, dice, date, counter, Wi-Fi QR and web-link buttons). "
         "Off: each click prints a new one, so 3 clicks = 3 new labels.</small></label>";
    h += "<script>(function(){var A=document.querySelectorAll('.brow select[name^=a]'),pool=document.getElementById('flpool'),ph=document.getElementById('flph');"
         // each row shows the settings of what its button does; a flier's own Print and options move under the first button set to it
         "function place(){var used={},n=0;[].slice.call(document.querySelectorAll('form.fl')).sort(function(a,b){return a.id.slice(1)-b.id.slice(1)}).forEach(function(f){pool.appendChild(f)});"
         "A.forEach(function(s,i){var r=s.closest('.brow'),slot=r.querySelector('.fhere'),v=+s.value;slot.textContent='';"
         "r.querySelectorAll('.bx').forEach(function(b){b.style.display=b.dataset.a==s.value?'flex':'none'});"
         "if(v>=1&&v<=" + String(FLIER_COUNT) + "){if(used[v]){var m=document.createElement('small');m.textContent='Same flier as Button '+used[v]+': its Print and options are there.';slot.appendChild(m)}"
         "else{used[v]=i+1;var f=document.getElementById('f'+v);if(f)slot.appendChild(f)}}});"
         "pool.querySelectorAll('form.fl').forEach(function(){n++});ph.style.display=n?'':'none';"
         "var d=false;A.forEach(function(s){if(s.value=='" + String(ACT_DATE) + "'||s.value=='" + String(ACT_CHECK) + "')d=true});document.getElementById('tzrow').style.display=d?'flex':'none'}"
         "document.querySelectorAll('select[name^=rm]').forEach(function(m){m.addEventListener('change',function(){m.parentNode.querySelector('.rng').style.display=m.value=='2'?'inline-flex':'none'})});"
         "function sv(){return fetch('/buttons',{method:'POST',body:new URLSearchParams(new FormData(document.getElementById('bf'))),redirect:'manual'})}"
         "document.querySelectorAll('.bp').forEach(function(b){b.onclick=function(){var k=b.dataset.k,m=document.getElementById('bs'+k);b.disabled=true;m.textContent='printing...';"
         "sv().then(function(){return fetch('/press?k='+k,{method:'POST'})}).then(function(r){m.textContent=r.ok?'sent: see the log if nothing comes out':'not sent'})"
         ".catch(function(){m.textContent='not sent: is the bridge reachable?'}).then(function(){b.disabled=false})}});"
         "var bt=document.getElementById('bootrows');function boot(){var on=bt.checked;document.querySelectorAll('.bootlab').forEach(function(x){x.hidden=!on});"
         "document.querySelectorAll('.bon').forEach(function(x){x.style.display=on?'':'none'});document.querySelectorAll('.boff').forEach(function(x){x.style.display=on?'none':''})}"
         "bt.addEventListener('change',function(){boot();sv()});boot();"
         "A.forEach(function(s,i){s.addEventListener('change',function(){place();var v=+s.value,f=document.getElementById('f'+v);"
         "if(v>=1&&v<=" + String(FLIER_COUNT) + "&&f&&f.closest('.brow')==s.closest('.brow')){f.querySelector('.flx').hidden=false;f.querySelector('.fls').setAttribute('aria-expanded',true)}"
         "var m=document.getElementById('bs'+(i+1));m.textContent='saving...';"
         "fetch('/buttons',{method:'POST',body:new URLSearchParams(new FormData(document.getElementById('bf'))),redirect:'manual'}).then(function(r){m.textContent=r.status==403?'locked: unlock at the top of the page':'saved'})"
         ".catch(function(){m.textContent='not saved: is the bridge reachable?'})})});place()})()</script>";
    h += "<button form=bf>Save button settings</button><br><small>A button's menu saves by itself when you change it; this saves the settings under it.</small>"
         "<details><summary><small>About the button choices</small></summary><ul class=hlp>"
         "<li><b>Reprint the last label:</b> repeats the last label sent from a computer, this page or the order queue. While a button is set to it, the board keeps that one label in memory until it restarts.</li>"
         "<li title=\"" LINK_TIP "\"><b>Print text from a web link:</b> the bridge opens the link when the button is pressed and prints the text it gets back, for example a weather report, a quote of the day or your own script. "
         "Only that button reaches the internet, and only when pressed.</li>"
         "<li><b>Password, dice, date, counter and Wi-Fi QR:</b> made on the board, no internet needed (the date needs it once, to set the clock). "
         "Passwords are never sent anywhere or logged. For the Wi-Fi QR, leave the network blank to use this bridge's own Wi-Fi; a guest password stays on the board (not in backups).</li>"
         "<li><b>Print</b> next to a row's settings works like pressing that button once, so you can try it without wiring anything.</li>"
         "<li><b>Label size:</b> all of these print at the size set under <a href=\"#lsize\">Label size</a> above.</li>"
         "<li><b>Double-click:</b> with the box above ticked, double-click prints the last label again (the same password, roll or number). Click once for a new one.</li>"
         "<li><b>Counter:</b> hold its button 2 seconds to start it over (the light flashes green), or use <b>Start over</b>.</li>"
         "<li><b>BOOT button:</b> with its box ticked, clicking BOOT 4 times does what Button 4 does (holding the last click does that row's hold: a flier's batch, or a counter starting over). "
         "Double-click-to-reprint doesn't apply to BOOT, since 2 clicks means row 2. Unticked, its clicks always pick Flier 1 to " + String(FLIER_COUNT) + ".</li></ul></details></div>";
    if (fsReady) { flush(); web.sendContent_P(FILE_TOOL); flush(); web.sendContent_P(COPY_TOOL); }
  }
  flush();
  h += "<div class=card><form method=post action=/save><b>Settings</b>"
       "<label>Wi-Fi name</label><input name=ssid value=\"" + htmlEsc(cfgSsid) + "\" required>"
       "<label>Wi-Fi password</label><input name=pass type=password placeholder=\"(unchanged)\">"
       "<label>Travel Wi-Fi name <small>(optional, for example your phone's hotspot)</small></label><input name=tssid value=\"" + htmlEsc(cfgTravelSsid) + "\" autocomplete=off>"
       "<label>Travel Wi-Fi password</label><input name=tpass type=password placeholder=\"" + String(cfgTravelPass.length() ? "(unchanged)" : "") + "\">"
       "<small>Take the bridge and printer on the road: when your home Wi-Fi isn't around, the bridge joins this one instead, "
       "and order labels keep coming through. It switches back by itself when it's home again. Clear the name to stop using it.</small>"
       "<label>Print queue URL <small>(optional)</small></label><input name=qurl value=\"" + htmlEsc(cfgQueueUrl) + "\" placeholder=\"https://.../print\">"
       + (cfgQueueUrl.endsWith("/print") ? "<small><a href=\"" + htmlEsc(cfgQueueUrl.substring(0, cfgQueueUrl.length() - 6)) + "/admin\" target=_blank rel=noopener>Open the Label Autopilot settings page</a></small>" : String("")) +
       "<label>Queue token <small>(optional)</small></label><input name=qtok type=password placeholder=\"" + String(cfgQueueToken.length() ? "(unchanged)" : "") + "\">"
       "<label>Printer language <small>(for shipping labels from the queue)</small></label><select name=lang style=\"width:100%;padding:10px;border:1px solid #ccc;border-radius:8px;font:inherit\">"
       "<option value=zpl" + String(cfgLang == "zpl" ? " selected" : "") + ">ZPL (Zebra, RONGTA, most 4x6 printers)</option>"
       "<option value=tspl" + String(cfgLang == "tspl" ? " selected" : "") + ">TSPL (Rollo and many budget label printers)</option></select>"
       "<label style=\"display:flex;gap:8px;align-items:center;font-weight:400\"><input type=checkbox name=offnote value=1 style=width:auto" + String(cfgOffNotice ? " checked" : "") + "> "
       "Print a notice label if orders can't come through for 2 hours</label>"
       "<label title=\"Optional. Anyone on your network can still open this page, see the status and print. Changing settings, buttons, fliers or the firmware asks for this password once per browser, and that browser stays unlocked for a year. Forgot it? In the first minute after plugging the board in, hold BOOT for 15 seconds (the light flashes green). It does not stop someone on the same Wi-Fi from printing to the printer directly: put customers on a guest network for that.\">Page password <small>(optional: protects changes, not printing)</small></label>"
       "<input name=pagepw type=password autocomplete=new-password title=\"Optional. Anyone on your network can still open this page, see the status and print. Changing settings, buttons, fliers or the firmware asks for this password once per browser, and that browser stays unlocked for a year. Forgot it? In the first minute after plugging the board in, hold BOOT for 15 seconds (the light flashes green). It does not stop someone on the same Wi-Fi from printing to the printer directly: put customers on a guest network for that.\" placeholder=\"" + String(pwSet() ? "(set: type a new one to change it)" : "(none: anyone on your network can change settings)") + "\">"
       "<small>Anyone on your network can still see this page and print; changes ask for the password once per browser. Forgot it? In the first minute after plugging the board in, hold BOOT for 15 seconds.</small>" +
       String(pwSet() ? "<label style=\"display:flex;gap:8px;align-items:center;font-weight:400\"><input type=checkbox name=pagepwoff value=1 style=width:auto><small>Remove the page password</small></label>" : "") +
       "<label>This board's name</label><input name=host value=\"" + htmlEsc(hostName) + "\" autocomplete=off spellcheck=false>"
       "<small>Replacing a board that broke? Type the old board's name here (for example <code>btl-printer-6b1c</code>; it's in your computer's printer settings, under Ports) "
       "and turn the old board off. Your computers' printers and bookmarks then find this board instead, with nothing to set up again. "
       "If the old board still works, use <b>Move everything to that board</b> on the old board's page instead: it copies the fliers and settings too. "
       "This board's own name is " + factoryName + ".</small>"
       "<button>Save and restart</button></form></div>";
  flush(); web.sendContent_P(PIN_TOOL);
  if (!setupMode) { flush(); web.sendContent_P(STAMP_TOOL); }   // for people without automatic labels, so it sits low on the page
  flush(); web.sendContent_P(LOG_TOOL);
  h += "<p style=\"margin:18px 4px 30px;text-align:center\"><small><b>BTL Print Bridge is a free passion project with no paid support.</b> "
       "Stuck? Search the problem, or paste the Troubleshooting log into an AI assistant. Found a bug or have an idea? "
       "<a href=\"https://github.com/BTLtech1/esp32-label-printer-bridge/issues\" target=_blank rel=noopener>Open an issue on GitHub</a> "
       "with the log and I'll look when I can.</small></p>";
  flush();
  web.sendContent("");
}

void handleSave() {
  cfgSsid = web.arg("ssid");
  if (web.arg("pass").length()) cfgPass = web.arg("pass");
  if (web.hasArg("tssid")) {
    String t = web.arg("tssid"); t.trim();
    if (t != cfgTravelSsid) cfgTravelPass = "";   // a different network: its old password doesn't apply
    cfgTravelSsid = t;
    if (web.arg("tpass").length()) cfgTravelPass = web.arg("tpass");
    if (!cfgTravelSsid.length()) cfgTravelPass = "";
  }
  cfgQueueUrl = web.arg("qurl"); cfgQueueUrl.trim();
  while (cfgQueueUrl.endsWith("/")) cfgQueueUrl.remove(cfgQueueUrl.length() - 1);
  if (web.arg("qtok").length()) cfgQueueToken = web.arg("qtok");
  if ((web.arg("lang") == "tspl" || web.arg("lang") == "zpl") && web.arg("lang") != cfgLang) setPrinterLang(web.arg("lang"), "Settings");
  cfgOffNotice = web.hasArg("offnote");
  String nh = web.arg("host"); nh.trim(); nh.toLowerCase(); if (nh.endsWith(".local")) nh.remove(nh.length() - 6);
  if (nh.length() && nh != hostName && validHost(nh)) { setHostPref(nh); logEvent("Board name changed to " + nh); hostName = nh; }
  if (web.hasArg("pagepwoff")) { pwStore(""); logEvent("Page password removed"); }
  else if (web.arg("pagepw").length()) { pwStore(web.arg("pagepw")); pwCookie(true); logEvent("Page password set (this browser stays unlocked)"); }
  saveSettings();
  web.send(200, "text/html", String(FPSTR(PAGE_HEAD)) + "<div class=card>Saved. Restarting&hellip; Reconnect to your normal Wi-Fi and open <a href=\"http://" + hostName + ".local/\">http://" + hostName + ".local</a></div>");
  serviceLogFile(true);
  delay(1500);
  ESP.restart();
}

// The TSPL test is sent as a picture, the one thing every TSPL printer understands.
void handleTestTspl() {
  const int W = 800, ROWB = W / 8, H = 232;
  uint8_t *bm = (uint8_t *)calloc(ROWB, H);
  bool ok = bm != nullptr;
  if (ok) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
      if (x < 4 || y < 4 || x >= W - 4 || y >= H - 4) bm[y * ROWB + (x >> 3)] |= 0x80 >> (x & 7);   // border
    drawText(bm, ROWB, W, H, 40, 36, "BTL Print Bridge", 7);
    drawText(bm, ROWB, W, H, 40, 110, "Wi-Fi printing works.", 5);
    drawText(bm, ROWB, W, H, 40, 170, "TSPL test (sent as a picture)", 4);
    for (int i = 0; i < ROWB * H; i++) bm[i] = ~bm[i];   // TSPL: 0 = black
    const char *head = "SIZE 100 mm,150 mm\r\nGAP 3 mm,0 mm\r\nCLS\r\n";
    ok = printerWrite((const uint8_t *)head, strlen(head));
    for (int y0 = 0; ok && y0 < H; y0 += 32) {
      int rows = min(32, H - y0);
      String cmd = "BITMAP 0," + String(40 + y0) + "," + String(ROWB) + "," + String(rows) + ",0,";
      ok = printerWrite((const uint8_t *)cmd.c_str(), cmd.length()) && printerWrite(bm + y0 * ROWB, rows * ROWB) && printerWrite((const uint8_t *)"\r\n", 2);
      delay(15);
    }
    if (ok) ok = printerWrite((const uint8_t *)"PRINT 1,1\r\n", 11);
    free(bm);
  }
  if (ok) jobsPrinted++;
  logEvent(ok ? "Printed TSPL test label" : "TSPL test FAILED (printer not ready)");
  web.sendHeader("Location", "/");
  web.send(303);
}

// The Print text card's language box and the "which one printed?" buttons. back=1 returns to the page.
String shareKey() { char k[12]; snprintf(k, sizeof k, "s%04x%04x", usbVid, usbPid); return String(k); }

// The person answered the "help others" card (shared or not): don't ask again for this printer
void handleShareDone() {
  if (printerReady && usbVid) { prefs.begin("bridge", false); prefs.putString(shareKey().c_str(), web.arg("s") == "1" ? "y" : "n"); prefs.end(); }
  if (web.arg("s") == "1") logEvent("Shared this printer's language to help others (" + printerModel + ", " + String(cfgLang == "tspl" ? "TSPL" : "ZPL") + ")");
  shareAsk = false;
  web.sendHeader("Location", "/"); web.send(303);
}

void handleSetLang() {
  String l = web.arg("l"); l.toLowerCase();
  if (l != "zpl" && l != "tspl") { web.send(400, "text/plain", "zpl or tspl"); return; }
  setPrinterLang(l, web.hasArg("back") ? "the test label that printed" : "the Print text card");
  langAsk = false;
  if (web.hasArg("back") && printerReady && usbVid) {   // confirmed from a test label: offer to share it, once per printer
    prefs.begin("bridge", true); shareAsk = !prefs.isKey(shareKey().c_str()); prefs.end();
  }
  if (web.hasArg("back")) { web.sendHeader("Location", "/"); web.send(303); }
  else web.send(200, "text/plain", "ok");
}

void handleTest() {
  const char *zpl = "^XA^PW812^FO40,40^GB730,300,4^FS^FO70,80^A0N,56,56^FDBTL Print Bridge^FS"
                    "^FO70,160^A0N,36,36^FDWi-Fi printing works.^FS^FO70,230^BY3^BCN,80,Y,N,N^FDBTL-OK^FS^XZ";
  bool ok = printerWrite((const uint8_t *)zpl, strlen(zpl));
  if (ok) jobsPrinted++;
  logEvent(ok ? "Printed test label" : "Test print FAILED (printer not ready)");
  web.sendHeader("Location", "/");
  web.send(303);
}

void handleFlier() {
  int n = web.arg("n").toInt();
  String act = web.arg("do");
  if (act == "stop") stopFlier();
  else if (n >= 1 && n <= FLIER_COUNT) {
    if (act == "print") startFlier(n, web.arg("copies").toInt());
    else if (act == "save") { captureSlot = n; captureUntil = millis() + CAPTURE_MINUTES * 60000UL;
      logEvent("Print your flier now: the next print will be saved as " + flierLabel(n)); }
    else if (act == "delete") { FFat.remove(flierPath(n)); logEvent("Deleted " + flierLabel(n)); }
    else if (act == "move") {
      // Move a flier to another slot. If that slot already holds one, the two trade places.
      int to = web.arg("to").toInt();
      if (to < 1 || to > FLIER_COUNT || to == n || !flierSize(n)) logEvent("Nothing to move");
      else if (jobLeft || captureSlot) logEvent("Can't move a flier while printing or saving one");
      else {
        const char *tmp = "/swap.bin";
        bool both = flierSize(to) > 0, ok = true;
        FFat.remove(tmp);
        if (both) ok = FFat.rename(flierPath(to), tmp);
        ok = ok && FFat.rename(flierPath(n), flierPath(to));
        if (ok && both) ok = FFat.rename(tmp, flierPath(n));
        if (ok) {
          String nm = flierName[n]; flierName[n] = flierName[to]; flierName[to] = nm;
          int b = flierBatch[n]; flierBatch[n] = flierBatch[to]; flierBatch[to] = b;
          Preferences p; p.begin("btl", false);
          for (int k : {n, to}) { p.putString(("f" + String(k)).c_str(), flierName[k]); p.putInt(("b" + String(k)).c_str(), flierBatch[k]); }
          p.end();
          logEvent("Moved " + flierLabel(to) + " to slot " + String(to) + (both ? ", swapped with slot " + String(n) : String("")));
        } else logEvent("Couldn't move the flier (storage problem)");
      }
    }
    if (act == "rename" || act == "save") {
      String nm = web.arg("name"); nm.trim();
      int b = constrain((int)web.arg("batch").toInt(), 1, 999);
      flierName[n] = nm; flierBatch[n] = b;
      Preferences p; p.begin("btl", false);
      p.putString(("f" + String(n)).c_str(), nm); p.putInt(("b" + String(n)).c_str(), b); p.end();
      if (act == "rename") logEvent("Saved settings for " + flierLabel(n));
    }
  }
  web.sendHeader("Location", n >= 1 && n <= FLIER_COUNT ? "/#f" + String(n) : String("/"));  // back to the same flier
  web.send(303);
}

// /raw: a print job uploaded from the page, streamed straight to the printer.
bool rawOk = false; size_t rawBytes = 0;
void handleRawUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) { rawOk = printerReady; rawBytes = 0; lastBegin(); }
  else if (u.status == UPLOAD_FILE_WRITE) { if (rawOk && !printerWrite(u.buf, u.currentSize)) rawOk = false; rawBytes += u.currentSize; }
  else if (u.status == UPLOAD_FILE_ABORTED) lastEnd(false);
}
void handleRawDone() {
  lastEnd(rawOk && rawBytes);
  if (rawOk && rawBytes) { jobsPrinted++; logEvent("Printed a label from the page"); web.send(200, "text/plain", "Sent to the printer."); }
  else { logEvent("Label from the page FAILED (printer not ready)"); web.send(200, "text/plain", "Printer not ready."); }
}

// /label: a finished label picture (PNG) from the page's "Stamp & print labels" card. The code is
// already drawn on it; it prints the same way as a shipping label from the order queue.
uint8_t *lblBuf = nullptr; size_t lblLen = 0; bool lblBad = false;
void handleLabelUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) { free(lblBuf); lblBuf = (uint8_t *)ps_malloc(MAX_JOB_BYTES); lblLen = 0; lblBad = !lblBuf; }
  else if (u.status == UPLOAD_FILE_WRITE) {
    if (!lblBad && lblLen + u.currentSize <= MAX_JOB_BYTES) { memcpy(lblBuf + lblLen, u.buf, u.currentSize); lblLen += u.currentSize; }
    else lblBad = true;
  } else if (u.status == UPLOAD_FILE_ABORTED) lblBad = true;
}
void handleLabelDone() {
  String msg; bool ok = false;
  if (!printerReady) msg = "Printer not ready.";
  else if (lblBad || !lblBuf) msg = "The label was too big for the bridge.";
  else if (!isPng(lblBuf, lblLen)) msg = "That isn't a label picture.";
  else {
    PngDec d;
    String err = decodePngLabel(lblBuf, lblLen, d);
    if (err.length()) msg = "Couldn't read the label (" + err + ").";
    else { lastBegin(); ok = printLabelImage(d, "", ""); lastEnd(ok); msg = ok ? "Printed." : "The printer stopped responding."; }
    freePng(d);
  }
  if (ok) {  // keep it for /lastlabel.png, trimmed to its real size
    jobsPrinted++;
    uint8_t *keep = (uint8_t *)ps_realloc(lblBuf, lblLen);
    if (keep) { free(lastPng); lastPng = keep; lastPngLen = lblLen; lblBuf = nullptr; }
  }
  free(lblBuf); lblBuf = nullptr;
  logEvent(ok ? String("Printed a stamped label from the page") : "Stamped label FAILED: " + msg);
  web.send(ok ? 200 : 500, "text/plain", msg);
}

// /update: new firmware uploaded from the page (Wi-Fi update).
String updErr; size_t updSeen = 0;
void handleUpdateUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) {
    updErr = ""; updSeen = 0;
    logEvent("Installing a firmware update...");
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) updErr = Update.errorString();
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (updErr.length()) return;
    if (updSeen == 0) {
      // An app image starts with 0xE9 and has the app-description magic 0xABCD5432 at byte 32.
      // This rejects the install-page file (which starts with the bootloader) and random files.
      bool okImg = u.currentSize >= 36 && u.buf[0] == 0xE9 && u.buf[32] == 0x32 && u.buf[33] == 0x54 && u.buf[34] == 0xCD && u.buf[35] == 0xAB;
      if (!okImg) { updErr = "that isn't a BTL Print Bridge update file (use btl-print-bridge-update.bin)"; Update.abort(); return; }
    }
    feedDogs();
    if (Update.write(u.buf, u.currentSize) != u.currentSize) updErr = Update.errorString();
    updSeen += u.currentSize;
  } else if (u.status == UPLOAD_FILE_END) {
    if (!updErr.length() && !Update.end(true)) updErr = Update.errorString();
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    Update.abort(); updErr = "upload interrupted";
  }
}
void handleUpdateDone() {
  if (updErr.length()) { logEvent("Update failed: " + updErr); web.send(500, "text/plain", updErr); return; }
  logEvent("Update installed, restarting");
  web.send(200, "text/plain", "ok");
  restartSoon = true; restartAt = millis() + 1500;
}

// ---------------------------------------------------------------- Wi-Fi
void startSetupMode() {
  setupMode = true;
  setupSince = millis();
  WiFi.mode(WIFI_AP);
  WiFi.softAP(SETUP_AP_NAME);
  dns.start(53, "*", WiFi.softAPIP());  // send every address to the setup page
  logEvent(String("Setup mode: join Wi-Fi '") + SETUP_AP_NAME + "' and open http://" + WiFi.softAPIP().toString());
}

// Joins one network, keeping the buttons working while it connects (saved fliers don't need Wi-Fi).
static bool joinWifi(const String &ssid, const String &pass) {
  WiFi.disconnect();
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) { serviceButtons(); serviceFlierJob(); updateLed(); delay(10); }
  return WiFi.status() == WL_CONNECTED;
}

void startWifi() {
  if (cfgSsid.isEmpty()) { startSetupMode(); return; }
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(hostName.c_str());
  bool homeSeen = true, travelSeen = false;
  if (cfgTravelSsid.length()) {   // a quick look around (about 2 s), so away from home it doesn't wait 20 s for the home Wi-Fi
    int n = WiFi.scanNetworks();
    if (n > 0) {
      homeSeen = false;
      for (int i = 0; i < n; i++) { if (WiFi.SSID(i) == cfgSsid) homeSeen = true; if (WiFi.SSID(i) == cfgTravelSsid) travelSeen = true; }
    }
    WiFi.scanDelete();
  }
  onTravelWifi = false;
  bool ok = false;
  if (homeSeen || !travelSeen) ok = joinWifi(cfgSsid, cfgPass);   // a hidden home network doesn't show in the scan: still try it
  if (!ok && cfgTravelSsid.length()) {
    if (homeSeen) logEvent("Couldn't join " + cfgSsid + ": trying the travel Wi-Fi");
    ok = onTravelWifi = joinWifi(cfgTravelSsid, cfgTravelPass);
  }
  if (!ok) {
    logEvent("Couldn't join " + cfgSsid + (cfgTravelSsid.length() ? " or the travel Wi-Fi" : ""));
    setupFromFail = true; startSetupMode(); return;
  }
  WiFi.setSleep(false);  // keeps network printing responsive
  MDNS.begin(hostName.c_str());
  MDNS.setInstanceName(hostName.c_str());
  MDNS.addService("http", "tcp", 80);
  MDNS.addService("pdl-datastream", "tcp", RAW_PRINT_PORT);
  rawServer.begin();
  logEvent(String(onTravelWifi ? "Travel Wi-Fi" : "Wi-Fi") + " connected: " + WiFi.localIP().toString());
}

// On the travel Wi-Fi (often a phone's data): every 5 minutes, look for the home Wi-Fi, and go back to it
// once it's in range. The look is a background scan; it waits while a label is printing.
void serviceTravelWifi() {
  if (!onTravelWifi) return;
  static uint32_t scanAt = 0;
  int n = WiFi.scanComplete();
  if (n >= 0) {
    bool home = false;
    for (int i = 0; i < n; i++) if (WiFi.SSID(i) == cfgSsid) home = true;
    WiFi.scanDelete();
    if (home && !jobLeft) { logEvent("Home Wi-Fi is in range again: restarting to join it"); serviceLogFile(true); delay(500); ESP.restart(); }
  } else if (n == WIFI_SCAN_FAILED && millis() - scanAt > 5 * 60000UL && !jobLeft) { scanAt = millis(); WiFi.scanNetworks(true); }
}

// ---------------------------------------------------------------- main

// ---- staying online. If Wi-Fi stays lost the board restarts itself (after 5 min, then 30 min, then
// every 2 h), carrying the last log lines and the outage time across the restart. If orders can't
// come through for 2 hours (no Wi-Fi, or the order queue can't be reached), it prints one notice label.
#define HOUR_MS 3600000UL
RTC_NOINIT_ATTR static uint32_t rtcMagic, rtcOffMs, rtcRestarts, rtcNoticed, rtcLogN;
RTC_NOINIT_ATTR static char rtcLog[10][LOG_CHARS];
static const uint32_t RTC_OK = 0xB71F0FF5;
static uint32_t offSince = 0, offCarry = 0, wifiLostAt = 0;
static bool offNoticed = false, queueKicked = false;

void restoreAfterRestart() {
  bool ours = rtcMagic == RTC_OK && esp_reset_reason() == ESP_RST_SW;
  if (ours) {
    if (rtcLogN > 10) rtcLogN = 10;
    if (prevLog.length()) logNote("Restarted by itself to get back online (what happened before is in the saved part above).");
    else {
      logNote("Restarted by itself to get back online. Before that:");
      for (uint32_t i = 0; i < rtcLogN; i++) { rtcLog[i][LOG_CHARS - 1] = 0; logNote((String("  ") + rtcLog[i]).c_str()); }
    }
    offCarry = rtcOffMs; offNoticed = rtcNoticed == 1;
  } else rtcRestarts = 0;
  rtcMagic = 0;
}

void restartToRecover(const String &why, uint32_t offMs) {
  logEvent(why);
  portENTER_CRITICAL(&logMux);
  uint16_t n = logCount < 10 ? logCount : 10;
  for (uint16_t i = 0; i < n; i++) memcpy(rtcLog[i], logText[(logNext + LOG_LINES - n + i) % LOG_LINES], LOG_CHARS);
  portEXIT_CRITICAL(&logMux);
  rtcLogN = n; rtcOffMs = offMs; rtcNoticed = offNoticed ? 1 : 0; rtcRestarts++; rtcMagic = RTC_OK;
  serviceLogFile(true);
  delay(300);
  ESP.restart();
}

// A plain notice in the printer's own fonts (4x6), so it needs no picture.
void printOfflineNotice(uint32_t offMs, bool wifiOk) {
  String hrs = String(offMs / HOUR_MS);
  String why = wifiOk ? "it can't reach the order queue (is the internet down?)" : "it can't connect to your Wi-Fi";
  String body = "No orders have come through for " + hrs + " hours: " + why + ". Check the internet and Wi-Fi, or unplug the bridge and plug it back in. Waiting orders print by themselves once it's back.";
  String job;
  if (cfgLang == "tspl") {
    job = "SIZE 101.6 mm,152.4 mm\r\nGAP 3 mm,0 mm\r\nDIRECTION 1\r\nCLS\r\nTEXT 40,50,\"5\",0,1,1,\"BRIDGE OFFLINE\"\r\n";
    int y = 170; String line;
    int i = 0;
    while (i < (int)body.length()) {   // wrap at about 44 characters per line
      int end = min((int)body.length(), i + 44);
      if (end < (int)body.length()) { int sp = body.lastIndexOf(' ', end); if (sp > i) end = sp; }
      line = body.substring(i, end); line.replace("\"", "'");
      job += "TEXT 40," + String(y) + ",\"3\",0,1,1,\"" + line + "\"\r\n";
      y += 36; i = end + 1;
    }
    job += "TEXT 40," + String(y + 30) + ",\"2\",0,1,1,\"" + hostName + ".local\"\r\nPRINT 1,1\r\n";
  } else {
    job = "^XA^PW812^LH0,0^FO40,60^A0N,90,90^FDBRIDGE OFFLINE^FS^FO40,190^A0N,46,46^FB730,12,10,L^FD" + body + "^FS"
          "^FO40,1100^A0N,32,32^FD" + hostName + ".local^FS^XZ";
  }
  bool ok = printerWrite((const uint8_t *)job.c_str(), job.length());
  logEvent(String(ok ? "Printed" : "Couldn't print") + " the offline notice (" + hrs + " h without orders)");
}

// In setup mode only because the saved Wi-Fi didn't answer (often the router was still starting after
// a power cut): if nobody joins the setup network, restart every 3 minutes to try the saved Wi-Fi again.
void serviceSetupRetry() {
  if (!setupFromFail) return;
  if (WiFi.softAPgetStationNum() > 0) { setupSince = millis(); return; }
  uint32_t off = offCarry + millis();
  // Away from home with the ear board (voice labels): it's in use, so don't restart (that would drop labels)
  // or print the offline notice. It still looks for the home Wi-Fi every 5 minutes (a 2-second scan),
  // and goes back to it once it's in range.
  if (earActive()) {
    setupSince = millis();
    static uint32_t scanAt = 0;
    int n = WiFi.scanComplete();
    if (n >= 0) {
      bool home = false;
      for (int i = 0; i < n; i++) if (WiFi.SSID(i) == cfgSsid || (cfgTravelSsid.length() && WiFi.SSID(i) == cfgTravelSsid)) home = true;
      WiFi.scanDelete();
      if (home) restartToRecover("A saved Wi-Fi is in range again: restarting to join it", off);
    } else if (n == WIFI_SCAN_FAILED && millis() - scanAt > 5 * 60000UL) { scanAt = millis(); WiFi.scanNetworks(true); }
    return;
  }
  if (!offNoticed && cfgOffNotice && cfgQueueUrl.length() && off >= 2 * HOUR_MS && printerReady) { offNoticed = true; printOfflineNotice(off, false); }
  if (millis() - setupSince > 3 * 60000UL) restartToRecover("Couldn't join the saved Wi-Fi: restarting to try again", off);
}

void serviceHealth() {
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  bool ok = wifiOk && !(cfgQueueUrl.length() && queueDown);
  // Orders arrive but keep failing to print for 10 min: restart, which resets the printer's USB
  // connection (the same thing unplugging did). Waits grow like the ones above if it keeps happening.
  if (queueFailSince && printerReady && !jobLeft) {
    uint32_t failWait = rtcRestarts == 0 ? 10 * 60000UL : rtcRestarts == 1 ? 30 * 60000UL : 2 * HOUR_MS;
    if (millis() - queueFailSince > failWait)
      restartToRecover("Orders failed to print for " + String((millis() - queueFailSince) / 60000) + " min: restarting to reset the printer connection", 0);
  }
  if (ok) {
    if (offSince && offNoticed) logEvent("Back online: orders can come through again");
    offSince = 0; offCarry = 0; wifiLostAt = 0; offNoticed = false; queueKicked = false;
    if (!queueFailSince) rtcRestarts = 0;
    return;
  }
  if (!offSince) offSince = millis();
  uint32_t off = offCarry + (millis() - offSince);
  if (!wifiOk) {
    if (!wifiLostAt) wifiLostAt = millis();
    uint32_t wait = rtcRestarts == 0 ? 5 * 60000UL : rtcRestarts == 1 ? 30 * 60000UL : 2 * HOUR_MS;
    if (millis() - wifiLostAt > wait && !jobLeft)
      restartToRecover("Wi-Fi lost for " + String((millis() - wifiLostAt) / 60000) + " min: restarting to get back online", off);
  } else {
    wifiLostAt = 0;
    // Wi-Fi says connected but the queue can't be reached: reconnect once, in case the link went stale.
    // If that doesn't bring it back, restart (a full restart resets the Wi-Fi chip, like unplugging).
    uint32_t here = millis() - offSince;   // this time since starting (off also counts before a restart)
    uint32_t wait = rtcRestarts == 0 ? 30 * 60000UL : rtcRestarts == 1 ? 60 * 60000UL : 2 * HOUR_MS;
    if (!queueKicked && here > 15 * 60000UL) { queueKicked = true; logEvent("Order queue unreachable for 15 min: reconnecting Wi-Fi"); WiFi.disconnect(); WiFi.reconnect(); }
    else if (queueKicked && here > wait && !jobLeft)
      restartToRecover("Order queue still unreachable after " + String(here / 60000) + " min: restarting to get back online", off);
  }
  if (!offNoticed && cfgOffNotice && cfgQueueUrl.length() && off >= 2 * HOUR_MS && printerReady && !jobLeft) {
    offNoticed = true;
    printOfflineNotice(off, wifiOk);
  }
}

// ---------------------------------------------------------------- voice labels (ear board)
// The ear board is a second ESP32-S3 with a microphone that turns speech into text by itself (BTL ear
// firmware). Hold its BOOT button, say the label, let go: the words arrive here and print as a label.
// It talks to this bridge over the air (ESP-NOW: board to board, no router or password), or over a wire
// (its TX, GPIO 17, to this board's GPIO 18, plus GND to GND). Lines: "BTLL" = listening, "BTLV <text>" =
// what it heard, "BTLE <text>" = its status. Over the air it calls "BTLH" on each Wi-Fi channel until a
// bridge answers "BTLA". A bridge only pairs while "Pair" was pressed on its voice page in the last
// 5 minutes, then listens to that one ear board only, so a stranger's board can't print labels here.
String voiceText, voiceNote, voiceBy;
uint32_t voiceSeq = 0;
bool voicePrinted = false, cfgVoicePrint = true;
bool cfgVoiceFlip = false;
bool cfgVoiceDigits = true;  // "twenty three" prints as "23" (numwords.h)   // turn voice labels 180 degrees, so they come out of the printer readable
float cfgVoiceW = 1.0f, cfgVoiceH = 1.0f;   // label size for voice labels, in inches

// Fits the words onto the voice label size as big as they go, centred, in the built-in 5x7 font scaled
// up, and sends it in the printer's language (same size rounding as the Print text card). A new line in
// the text starts a new line on the label. keepCase leaves small letters small (passwords).
static bool voiceLabelSize(int &W, int &H) {
  const int DPI = 203;
  W = ((int)lroundf(cfgVoiceW * DPI) + 7) / 8 * 8; H = (int)lroundf(cfgVoiceH * DPI);
  return !(W < 64 || H < 64 || W > 832 || H > 2436);
}
static bool sendLabelBitmap(uint8_t *bm, int W, int H);
static bool printTextLabel(String t, bool keepCase) {
  if (!keepCase) t.toUpperCase();
  String words[40]; int nw = 0;
  for (int a = 0; a < (int)t.length() && nw < 40; ) {
    if (t[a] == ' ' || t[a] == '\r') { a++; continue; }
    if (t[a] == '\n') { words[nw++] = "\n"; a++; continue; }
    int b = a; while (b < (int)t.length() && t[b] != ' ' && t[b] != '\n' && t[b] != '\r') b++;
    words[nw++] = t.substring(a, b);
    a = b;
  }
  if (!nw) return false;
  int W, H; if (!voiceLabelSize(W, H)) return false;
  int RB = W / 8;
  int margin = max(8, min(W, H) / 16);
  if (!labelFontOk()) return false;
  int asc, desc, gap; stbtt_GetFontVMetrics(&labelFontInfo, &asc, &desc, &gap);
  String lines[24]; int nl = 0; float best = 0;
  // The biggest size where the words fit: words stay whole if any size allows it; only very long words get
  // split across lines. Sizes step down by about 4% from the full label height.
  for (int pass = 0; pass < 2 && !best; pass++) {
    for (float px = H - 2 * margin; px >= 10 && !best; px *= 0.96f) {
      float sc = stbtt_ScaleForPixelHeight(&labelFontInfo, px);
      int lh = (int)ceilf((asc - desc) * sc * 1.05f), maxW = W - 2 * margin;
      nl = 0; String cur = ""; bool ok = true;
      for (int i = 0; i < nw && ok; i++) {
        String w = words[i];
        if (w == "\n") { if (cur.length()) { lines[nl++] = cur; cur = ""; } continue; }
        if (smoothWidth(w, sc) > maxW) {
          if (!pass) { ok = false; break; }
          if (cur.length()) { lines[nl++] = cur; cur = ""; }
          while (smoothWidth(w, sc) > maxW && nl < 23) {
            int k = 1; while (k < (int)w.length() && smoothWidth(w.substring(0, k + 1), sc) <= maxW) k++;
            lines[nl++] = w.substring(0, k); w = w.substring(k);
          }
        }
        if (!cur.length()) cur = w;
        else if (smoothWidth(cur + " " + w, sc) <= maxW) cur += " " + w;
        else { lines[nl++] = cur; cur = w; }
        if (nl >= 23) ok = false;
      }
      if (ok && cur.length()) lines[nl++] = cur;
      if (ok && nl > 0 && nl * lh <= H - 2 * margin) best = px;
    }
  }
  if (!best) return false;
  uint8_t *bm = (uint8_t *)ps_calloc(RB * H, 1);
  if (!bm) return false;
  float sc = stbtt_ScaleForPixelHeight(&labelFontInfo, best);
  int lh = (int)ceilf((asc - desc) * sc * 1.05f), top = (H - nl * lh) / 2;
  for (int i = 0; i < nl; i++)
    drawSmooth(bm, RB, W, H, (W - smoothWidth(lines[i], sc)) / 2.0f, top + i * lh + (int)lroundf(asc * sc), lines[i], sc);
  bool ok = sendLabelBitmap(bm, W, H);
  free(bm);
  return ok;
}
static bool printVoiceLabel(String t) { return printTextLabel(t, false); }

// The phone page and its address for shortcuts: POST /say with text=words (n=copies, caps=0 keeps small letters)
// prints them at the shared Label size, wrapped and as big as they fit. The answer is one plain line.
// With again=1 it prints the last spoken or phone label once more (kept until the bridge restarts).
static String lastWords; static bool lastWordsCaps = true;
void handleSayPage() {
  String h = FPSTR(SAY_PAGE);
  h.replace("@W@", String(cfgVoiceW, 2)); h.replace("@H@", String(cfgVoiceH, 2));
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "text/html", h);
}
void handleSay() {
  bool again = web.arg("again") == "1", caps = again ? lastWordsCaps : web.arg("caps") != "0";
  if (again && !lastWords.length()) { web.send(404, "text/plain", "Nothing to print again yet."); return; }
  std::string raw = (again ? lastWords : web.arg("text")).c_str(), plain;
  if (raw.size() > 600) { web.send(400, "text/plain", "That's too long for a label."); return; }
  plainLetters(raw, plain);
  String t = plain.c_str(); t.trim();
  int n = web.hasArg("n") ? constrain((int)web.arg("n").toInt(), 1, 20) : 1;
  if (!t.length()) { web.send(400, "text/plain", "No words to print."); return; }
  if (!printerReady) { web.send(503, "text/plain", "The bridge has no printer connected (is it on?)"); return; }
  if (batchBusy()) { web.send(503, "text/plain", "The printer is busy with fliers. Try again in a moment."); return; }
  int done = 0;
  while (done < n && printTextLabel(t, !caps)) { done++; feedDogs(); }
  if (done) { lastWords = t; lastWordsCaps = caps; }
  String one = t; one.replace("\n", " ");
  logEvent("Phone: " + String(done == n ? "printed \"" : "COULDN'T print \"") + one + "\"" + (n > 1 ? " x " + String(done) : String("")));
  if (done == n) web.send(200, "text/plain", "Printed \"" + one + "\"" + (n > 1 ? " x " + String(n) : String("")));
  else web.send(500, "text/plain", done ? "Only " + String(done) + " of " + String(n) + " printed." : String("The printer didn't take it, or the words don't fit this label size."));
}

// Sends a 1-bit picture (1 = black, W/8 bytes per row) as one label in the printer's language.
static bool sendLabelBitmap(uint8_t *bm, int W, int H) {
  const int DPI = 203; int RB = W / 8;
  static char buf[2048]; size_t n = 0; bool ok = true;
  auto flush = [&]() { if (ok && n) ok = printerWrite((const uint8_t *)buf, n); n = 0; return ok; };
  auto put = [&](const char *p, size_t l) { while (l && ok) { size_t k = min(l, sizeof buf - n); memcpy(buf + n, p, k); n += k; p += k; l -= k; if (n == sizeof buf) flush(); } };
  auto puts_ = [&](const String &x) { put(x.c_str(), x.length()); };
  auto blank = [&](int y0, int rows) { for (int i = y0 * RB, e = (y0 + rows) * RB; i < e; i++) if (bm[i]) return false; return true; };
  const int BAND = 32;
  lastBegin();
  if (cfgLang == "tspl") {
    // SET TEAR ON: after printing, feed the label out to the tear bar (and pull back before the next one);
    // without it some printers (PM-241) stop with a small label only halfway out
    char hdr[128]; snprintf(hdr, sizeof hdr, "SIZE %.1f mm,%.1f mm\r\nGAP 3 mm,0 mm\r\nSET TEAR ON\r\nDIRECTION %d\r\nCLS\r\n", W * 25.4f / DPI, H * 25.4f / DPI, cfgVoiceFlip ? 1 : 0);
    puts_(hdr);
    for (int y0 = 0; y0 < H && ok; y0 += BAND) {
      int rows = min(BAND, H - y0); if (blank(y0, rows)) continue;
      puts_("BITMAP 0," + String(y0) + "," + String(RB) + "," + String(rows) + ",0,");
      for (int i = y0 * RB, e = (y0 + rows) * RB; i < e; i++) { char c = (char)(~bm[i]); put(&c, 1); }   // TSPL: 0 = black
      puts_("\r\n"); flush(); delay(15);
    }
    puts_("PRINT 1,1\r\n"); flush();
  } else {
    puts_("^XA^SZ2^JMA^MCY^PMN^PW" + String(W) + "^MNW^LL" + String(H) + "~JSN^JZY^LH0,0^LRN^XZ");
    puts_("^XA^PW" + String(W) + "^LL" + String(H) + "^LH0,0" + String(cfgVoiceFlip ? "^POI" : "^PON"));
    static const char HX[] = "0123456789ABCDEF";
    for (int y0 = 0; y0 < H && ok; y0 += BAND) {
      int rows = min(BAND, H - y0), bytes = rows * RB; if (blank(y0, rows)) continue;
      puts_("^FO0," + String(y0) + "^GFA," + String(bytes) + "," + String(bytes) + "," + String(RB) + ",");
      for (int i = y0 * RB, e = (y0 + rows) * RB; i < e; i++) { char h2[2] = {HX[bm[i] >> 4], HX[bm[i] & 15]}; put(h2, 2); }
      puts_("^FS"); flush(); delay(15);
    }
    puts_("^XZ"); flush();
  }
  lastEnd(ok);
  if (ok) jobsPrinted++;
  return ok;
}

// "Print text from a web link" buttons: fetch the link, keep its plain text and print it like a voice label.
// Pages that answer in HTML get their tags stripped, which works for simple pages; plain text is best.
static String linkText(const String &raw) {
  String t = raw;
  if (t.indexOf('<') >= 0 && t.indexOf('>') > t.indexOf('<')) {   // looks like HTML
    for (const char *tag : {"script", "style", "head"}) {
      String o = String("<") + tag, c = String("</") + tag + ">";
      String lo = t; lo.toLowerCase();
      int a;
      while ((a = lo.indexOf(o)) >= 0) {
        int b = lo.indexOf(c, a); b = b < 0 ? lo.length() : b + c.length();
        t.remove(a, b - a); lo.remove(a, b - a);
      }
    }
    String o; bool in = false;
    for (size_t i = 0; i < t.length(); i++) { char ch = t[i]; if (ch == '<') { in = true; o += ' '; } else if (ch == '>') in = false; else if (!in) o += ch; }
    t = o;
    t.replace("&nbsp;", " "); t.replace("&amp;", "&"); t.replace("&deg;", ""); t.replace("&quot;", "\""); t.replace("&#39;", "'"); t.replace("&lt;", "<"); t.replace("&gt;", ">");
  }
  String o;   // plain characters only (the label font has no others); a degree sign is dropped, so 46°F prints as 46F
  for (size_t i = 0; i < t.length(); i++) {
    uint8_t ch = (uint8_t)t[i];
    if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
    if (ch < 32 || ch > 126) continue;
    if (ch == ' ' && (!o.length() || o[o.length() - 1] == ' ')) continue;
    o += (char)ch;
  }
  o.trim();
  if (o.length() > 200) { int c = o.lastIndexOf(' ', 200); o = o.substring(0, c > 120 ? c : 200); }
  return o;
}
// ---- built-in button actions (printed at the shared Label size, same as voice labels)
// Unbiased random number 0..n-1 from the chip's hardware random number generator.
static uint32_t rnd(uint32_t n) { if (n < 2) return 0; uint32_t lim = UINT32_MAX - UINT32_MAX % n, r; do r = esp_random(); while (r >= lim); return r % n; }
// No look-alike characters (0/O/o, 1/l/I), and at least one capital, small letter, number and symbol.
static String makePassword(int len) {
  static const char U[] = "ABCDEFGHJKMNPQRSTUVWXYZ", Lw[] = "abcdefghijkmnpqrstuvwxyz", D[] = "23456789", S[] = "!#$%*+-=?@";
  String all = String(U) + Lw + D + S, pw;
  for (;;) {
    pw = ""; for (int i = 0; i < len; i++) pw += all[rnd(all.length())];
    bool u = false, l = false, d = false, y = false;
    for (size_t i = 0; i < pw.length(); i++) { char c = pw[i]; if (strchr(U, c)) u = true; else if (strchr(Lw, c)) l = true; else if (strchr(D, c)) d = true; else y = true; }
    if (u && l && d && y) return pw;
  }
}
static String dateText(time_t t) {
  static const char *M[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  struct tm tmv; localtime_r(&t, &tmv);
  return String(M[tmv.tm_mon]) + " " + String(tmv.tm_mday) + " " + String(tmv.tm_year + 1900);
}
// Wi-Fi join code (the format phone cameras understand); \ ; , : and " are escaped.
static String wifiQrText(const String &ssid, const String &pass) {
  auto esc = [](const String &v) { String o; for (size_t i = 0; i < v.length(); i++) { char c = v[i]; if (strchr("\\;,:\"", c)) o += '\\'; o += c; } return o; };
  return "WIFI:T:" + String(pass.length() ? "WPA" : "nopass") + ";S:" + esc(ssid) + ";" + (pass.length() ? "P:" + esc(pass) + ";" : String("")) + ";";
}
// A QR code as big as fits, with a short caption under it.
static bool printQrLabel(const String &payload, String caption) {
  static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
  if (!qrcodegen_encodeText(payload.c_str(), tmp, qr, qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true)) return false;
  int W, H; if (!voiceLabelSize(W, H)) return false;
  int RB = W / 8, size = qrcodegen_getSize(qr), margin = max(8, min(W, H) / 16);
  // caption in the smooth font, at most about a ninth of the label tall, shrunk to fit the width
  float csc = 0; int capH = 0, cAsc = 0;
  if (caption.length() && labelFontOk()) {
    int asc, desc, gap; stbtt_GetFontVMetrics(&labelFontInfo, &asc, &desc, &gap);
    for (float px = max(14, H / 9); px >= 10; px -= 1) { float sc = stbtt_ScaleForPixelHeight(&labelFontInfo, px); if (smoothWidth(caption, sc) <= W - 2 * margin) { csc = sc; break; } }
    if (csc) { capH = (int)ceilf((asc - desc) * csc * 1.25f); cAsc = (int)lroundf(asc * csc); }
  }
  int cs = csc > 0;
  int m = min(W - 2 * margin, H - 2 * margin - capH) / size;
  if (m < 2 && cs) { cs = 0; csc = 0; capH = 0; m = min(W, H) - 2 * margin; m /= size; }
  if (m < 2) return false;   // too small to scan on this label size
  uint8_t *bm = (uint8_t *)ps_calloc(RB * H, 1);
  if (!bm) return false;
  int qs = size * m, top = (H - qs - capH) / 2, left = (W - qs) / 2;
  for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) if (qrcodegen_getModule(qr, x, y))
    for (int yy = top + y * m; yy < top + (y + 1) * m; yy++) for (int xx = left + x * m; xx < left + (x + 1) * m; xx++) bm[yy * RB + (xx >> 3)] |= 0x80 >> (xx & 7);
  if (cs) drawSmooth(bm, RB, W, H, (W - smoothWidth(caption, csc)) / 2.0f, top + qs + (capH - cAsc) / 2 + cAsc - capH / 8, caption, csc);
  bool ok = sendLabelBitmap(bm, W, H);
  free(bm);
  return ok;
}
// Prints what this button printed last again: the same password, number or roll (a double-click).
static bool reprintLast(int k, int copies) {
  if (!btnLast[k].length()) return false;
  int a = btnAct[k], done = 0;
  for (int n = 0; n < copies; n++) {
    bool ok;
    if (a == ACT_WIFIQR) { int c = btnLast[k].indexOf('\x1f'); ok = c > 0 && printQrLabel(btnLast[k].substring(0, c), btnLast[k].substring(c + 1)); }
    else ok = printTextLabel(btnLast[k], a == ACT_PASS);
    if (!ok) break;
    done++;
  }
  logEvent("Button " + String(k) + (done ? " printed its last label again" + (done > 1 ? " x" + String(done) : String("")) : String(" FAILED to print its last label again")));
  return true;
}
// "Is everything connected?" (1.38.0): asks the order queue the way a real order does (same address, same token)
// and says what happened. A waiting label isn't taken: the normal check prints it a few seconds later.
static String orderCheckText(bool &good) {
  good = false;
  if (cfgQueueUrl.isEmpty()) return "NOT SET UP\nNo order queue is set on this bridge";
  if (WiFi.status() != WL_CONNECTED) return "NOT CONNECTED\nNo Wi-Fi";
  WiFiClientSecure tls; tls.setInsecure();   // as in pollQueue
  HTTPClient http; http.setTimeout(8000); http.setConnectTimeout(8000);
  const char *hdrs[] = {"X-Job-Id"};
  if (!http.begin(tls, cfgQueueUrl + "/next")) return "NOT CONNECTED\nThe order queue address is wrong";
  http.collectHeaders(hdrs, 1);
  http.addHeader("X-Bridge-Accepts", "image/png");
  http.addHeader("Authorization", "Bearer " + cfgQueueToken);
  int code = http.GET();
  String id = code == 200 ? http.header("X-Job-Id") : String("");
  http.end();
  if (code <= 0) return "NOT CONNECTED\nCan't reach the order queue. Is the internet down?";
  if (code == 401 || code == 403) return "NOT CONNECTED\nThe order queue refused the token";
  if (code != 200 && code != 204) return "NOT CONNECTED\nThe order queue has a problem (error " + String(code) + ")";
  good = true;
  if (code == 204 || printedBefore(id)) return "ORDERS CONNECTED\n0 labels waiting";   // printedBefore: just printed, the queue hasn't caught up
  return "ORDERS CONNECTED\nLabels are waiting and print next";
}
static void serviceCheck(int k) {
  bool good; String t = orderCheckText(good), said = t; said.replace("\n", ": ");
  time_t now = time(nullptr);
  if (now > 1700000000) { struct tm tm; localtime_r(&now, &tm); char b[16]; strftime(b, sizeof b, "%I:%M %p", &tm); t += "\n" + dateText(now) + " " + String(b[0] == '0' ? b + 1 : b); }
  bool ok = printTextLabel(t, true);
  if (good && ok) greenUntil = millis() + 1500; else redUntil = millis() + 1500;
  logEvent("Button " + String(k) + " checked the orders: " + said + (ok ? "" : ". The label didn't print"));
}
static void serviceBuiltIn(int k, int copies) {
  BtnCfg &c = bcfg[k]; int a = btnAct[k];
  if (!printerReady) { logEvent("Button " + String(k) + " FAILED (printer not ready)"); return; }
  if (a == ACT_CHECK) { serviceCheck(k); return; }   // always a fresh check, never a copy of an old one
  if (cfgDblReprint) { if (copies >= 2 && reprintLast(k, copies - 1)) return; copies = 1; }   // double-click: the last one again
  if (a == ACT_DATE && time(nullptr) < 1700000000) {
    redUntil = millis() + 700;
    logEvent("Button " + String(k) + ": the bridge doesn't know today's date yet (it sets its clock from the internet a few seconds after joining Wi-Fi)");
    return;
  }
  int done = 0; String shown;
  for (int n = 0; n < copies; n++) {
    String t; bool ok;
    if (a == ACT_PASS) ok = printTextLabel(t = makePassword(c.plen), true);
    else if (a == ACT_RANDOM) {
      if (c.rmode == 1) t = rnd(2) ? "Heads" : "Tails";
      else if (c.rmode == 2) { long lo = min(c.rlo, c.rhi), hi = max(c.rlo, c.rhi); t = String(lo + (long)rnd((uint32_t)(hi - lo + 1))); }
      else t = String(1 + rnd(6));
      ok = printTextLabel(t, false);
    } else if (a == ACT_DATE) {
      time_t now = time(nullptr);
      t = (c.words.length() ? c.words + " " : String("")) + dateText(now);
      if (c.days > 0) t += "\nUse by " + dateText(now + (time_t)c.days * 86400);
      ok = printTextLabel(t, false);
    } else if (a == ACT_COUNT) {
      t = c.prefix + counterText(c, c.cnext);
      ok = printTextLabel(t, false);
      if (ok) c.cnext++;
    } else if (a == ACT_WIFIQR) {
      String ss = c.wname.length() ? c.wname : cfgSsid, pw = c.wname.length() ? c.wpass : cfgPass;
      t = "Wi-Fi: " + ss;
      ok = ss.length() && printQrLabel(wifiQrText(ss, pw), t);
    } else return;
    if (!ok) break;
    done++;
    btnLast[k] = a == ACT_WIFIQR ? wifiQrText(c.wname.length() ? c.wname : cfgSsid, c.wname.length() ? c.wpass : cfgPass) + "\x1f" + t : t;
    if (a != ACT_PASS) { t.replace("\n", " / "); shown += (shown.length() ? ", " : "") + t; }
  }
  if (a == ACT_COUNT && done) { Preferences p; p.begin("btl", false); putBtnInt(p, "cn", k, c.cnext); p.end(); }
  if (done) logEvent("Button " + String(k) + " printed " + (a == ACT_PASS ? (done > 1 ? String(done) + " passwords (not logged)" : String("a password (not logged)")) : shown));
  else { redUntil = millis() + 700; logEvent("Button " + String(k) + " FAILED (" + String(printerReady ? "doesn't fit the label size set under Label size" : "printer not ready") + ")"); }
}
void serviceLink() {
  if (pwResetPending) { pwResetPending = false; pwStore(""); greenUntil = millis() + 2500; logEvent("Page password removed (BOOT held 15 seconds after plugging in)"); }
  if (countResetPending) {
    int k = countResetPending; countResetPending = 0;
    bcfg[k].cnext = 1; { Preferences p; p.begin("btl", false); putBtnInt(p, "cn", k, 1); p.end(); }
    greenUntil = millis() + 700;
    logEvent("Button " + String(k) + "'s counter starts over: next is " + bcfg[k].prefix + counterText(bcfg[k], 1));
  }
  if (!linkPending || batchBusy()) return;
  int k = linkPending, copies = linkCopies; linkPending = 0;
  if (btnAct[k] != ACT_LINK) { serviceBuiltIn(k, copies); return; }
  if (!printerReady) { logEvent("Button " + String(k) + " link FAILED (printer not ready)"); return; }
  if (cfgDblReprint) { if (copies >= 2 && reprintLast(k, copies - 1)) return; copies = 1; }   // double-click: the last text again, without fetching
  String url = btnUrl[k];
  if (!validUrl(url)) { redUntil = millis() + 700; logEvent("Button " + String(k) + " has no web link set: add one under Extra buttons"); return; }
  if (!printerReady) { logEvent("Button " + String(k) + " link FAILED (printer not ready)"); return; }
  if (WiFi.status() != WL_CONNECTED) { redUntil = millis() + 700; logEvent("Button " + String(k) + " link FAILED (no Wi-Fi)"); return; }
  WiFiClientSecure tls; tls.setInsecure();   // only reads public text; nothing is sent but the request itself
  WiFiClient plain;
  HTTPClient http; http.setTimeout(8000); http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("curl/8 (BTL Print Bridge)");   // some text services answer browsers with a full web page
  bool ok = url.startsWith("https://") ? http.begin(tls, url) : http.begin(plain, url);
  int code = ok ? http.GET() : -1;
  String body;
  if (code == 200) {
    WiFiClient *st = http.getStreamPtr(); uint32_t until = millis() + 8000; int len = http.getSize();
    while (body.length() < 6000 && millis() < until && (http.connected() || st->available()) && (len < 0 || (int)body.length() < len)) {
      while (st->available() && body.length() < 6000) body += (char)st->read();
      delay(5);
    }
  }
  http.end();
  if (code != 200) { redUntil = millis() + 700; logEvent("Button " + String(k) + " link FAILED (" + (code < 0 ? String("no answer") : "HTTP " + String(code)) + ")"); return; }
  String t = linkText(body);
  if (!t.length()) { redUntil = millis() + 700; logEvent("Button " + String(k) + ": the link sent back no text to print"); return; }
  int done = 0;
  for (int c = 0; c < copies; c++) { if (!printVoiceLabel(t)) break; done++; }
  if (done) btnLast[k] = t;
  if (done) logEvent("Button " + String(k) + " printed from its link" + (done > 1 ? " x" + String(done) : String("")) + ": " + t);
  else { redUntil = millis() + 700; logEvent("Button " + String(k) + " link FAILED (" + String(printerReady ? "too much text for the label size" : "printer not ready") + "): " + t); }
}

// Shows, logs and (if printing is on) prints what an ear board heard. The last few results are kept (voice.json's
// "recent"), so a page that looks once a second misses none when two ears answer close together.
#define VOICE_RECENT 4
struct VoiceHit { uint32_t seq = 0; String text, note, by, from; bool printed = false; };
static VoiceHit voiceRecent[VOICE_RECENT];
static String voiceFrom;   // address of the ear that heard it ("" = the wired one)
void voiceDeliver(String t, const String &extra = "") {   // extra: a remark to show beside the result
  t.trim();
  if (cfgVoiceDigits) t = String(spokenNumbersToDigits(std::string(t.c_str())).c_str());
  voiceText = t; voiceNote = ""; voicePrinted = false;
  if (!t.length()) voiceNote = "Didn't hear any words. Talk a bit louder or closer to the mic.";
  else if (!cfgVoicePrint) voiceNote = "Printing is off on the voice page.";
  else if (!printerReady) voiceNote = "Heard it, but no printer is connected.";
  else { voicePrinted = printVoiceLabel(t); if (voicePrinted) { lastWords = t; lastWordsCaps = true; } if (!voicePrinted) voiceNote = "The printer didn't take the label."; }
  if (extra.length()) voiceNote += (voiceNote.length() ? " " : "") + extra;
  voiceSeq++;
  VoiceHit &h = voiceRecent[voiceSeq % VOICE_RECENT];
  h.seq = voiceSeq; h.text = voiceText; h.note = voiceNote; h.by = voiceBy; h.from = voiceFrom; h.printed = voicePrinted;
  logEvent("Voice: heard \"" + t + "\"" + (voicePrinted ? ", printed" : "") + (extra.length() ? ". " + extra : String("")));
}

// ---- ear boards. Up to EAR_MAX can be paired with this bridge at once, each with its own name, firmware version
// and status; a wired ear needs no pairing. In voice.json the single-ear fields (earmac, earver, ...) describe the
// ear heard from most recently, and "ears" lists them all.
#define EAR_MAX 4
struct Ear {
  bool used = false; uint8_t mac[6] = {0};
  String name, version, status;      // nickname ("Kitchen ear"), "BTLI <version>", its last status line
  uint32_t heardAt = 0;              // last message over the air (it checks in every 30 s while awake)
  uint32_t queryAt = 0, listenAt = 0;
  bool listening = false;            // its record key is held
};
static Ear ears[EAR_MAX];
bool earListening = false, earSeen = false, earPaired = false;   // an ear is listening / an ear has talked / at least one is paired
static String wireStatus; static bool wireListening = false; static uint32_t wireListenAt = 0;   // the wired ear
static uint32_t earStrangerLog = 0, earPairUntil = 0;
static String earLine;

static String macText(const uint8_t *m) { char b[20]; snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]); return String(b); }
static bool macParse(const String &s, uint8_t *m) {
  unsigned v[6]; char extra;
  if (sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &extra) != 6) return false;
  for (int i = 0; i < 6; i++) m[i] = (uint8_t)v[i];
  return true;
}
static int earCount() { int n = 0; for (Ear &e : ears) if (e.used) n++; return n; }
static int earFind(const uint8_t *mac) { for (int i = 0; i < EAR_MAX; i++) if (ears[i].used && !memcmp(ears[i].mac, mac, 6)) return i; return -1; }
static int earFindText(const String &s) { uint8_t m[6]; return macParse(s, m) ? earFind(m) : -1; }
// the ear heard from most recently (else the first paired one), or -1
static int earNewest() {
  int best = -1;
  for (int i = 0; i < EAR_MAX; i++) if (ears[i].used && (best < 0 || (ears[i].heardAt && (!ears[best].heardAt || millis() - ears[i].heardAt < millis() - ears[best].heardAt)))) best = i;
  return best;
}
static String earShort(const Ear &e) { return e.name.length() ? e.name : macText(e.mac); }                                  // "Kitchen ear" or its address
static String earLabel(const Ear &e) { return e.name.length() ? e.name + " (" + macText(e.mac) + ")" : macText(e.mac); }    // "Kitchen ear (AA:BB:..)"
// "In use" for 30 minutes after an ear was last heard (it dozes after 5 idle minutes and stops checking in)
bool earActive() { for (Ear &e : ears) if (e.used && e.heardAt && millis() - e.heardAt < 30 * 60000UL) return true; return false; }
// the paired ears' names for the main page ("Kitchen ear, Red top ear"); "2 ear boards" style counts when unnamed
String earSummary() {
  String s; int n = 0, unnamed = 0;
  for (Ear &e : ears) if (e.used) { n++; if (e.name.length()) { if (s.length()) s += ", "; s += e.name; } else unnamed++; }
  if (n > 1 && unnamed) s += String(s.length() ? " and " : "") + String(unnamed) + (s.length() ? " more" : " ear boards");
  return s;
}
static void earListenRefresh() { earListening = wireListening; for (Ear &e : ears) if (e.used && e.listening) earListening = true; }

// Paired ears are kept as a list of addresses ("earmacs"); "earmac" (the first one) is what firmware before 1.34 read.
static void earsSave() {
  uint8_t b[6 * EAR_MAX]; int n = 0;
  for (Ear &e : ears) if (e.used) { memcpy(b + 6 * n, e.mac, 6); n++; }
  Preferences p; p.begin("bridge", false);
  if (n) { p.putBytes("earmacs", b, 6 * n); p.putBytes("earmac", b, 6); } else { p.remove("earmacs"); p.remove("earmac"); }
  p.end();
  earPaired = n > 0;
}
// A nickname for each ear board, so two boards can be told apart. Kept under the board's address in its own
// settings area, so it survives Forget and comes back when that board is paired again.
static String earNameKey(const Ear &e) { char b[16]; snprintf(b, sizeof b, "%02x%02x%02x%02x%02x%02x", e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5]); return String(b); }
static void earNameLoad(Ear &e) { Preferences p; p.begin("earnames", false); e.name = p.getString(earNameKey(e).c_str(), ""); p.end(); }
static void earNameSave(Ear &e, const String &typed) {
  String n; for (char ch : typed) if ((uint8_t)ch >= 0x20 && ch != 0x7f) n += ch;   // no control characters
  n.trim();
  if (n.length() > 24) {   // 24 bytes at most, cut between characters (not inside an accented letter or emoji)
    n = n.substring(0, 24);
    while (n.length() && ((uint8_t)n[n.length() - 1] & 0xC0) == 0x80) n.remove(n.length() - 1);
    if (n.length() && (uint8_t)n[n.length() - 1] >= 0xC0) n.remove(n.length() - 1);
    n.trim();
  }
  if (n == e.name) return;
  e.name = n;
  Preferences p; p.begin("earnames", false);
  if (n.length()) p.putString(earNameKey(e).c_str(), n); else p.remove(earNameKey(e).c_str());
  p.end();
  logEvent(n.length() ? "Voice: ear board " + macText(e.mac) + " named \"" + n + "\"" : "Voice: ear board " + macText(e.mac) + " has no name now");
}
static void earsLoad() {
  uint8_t b[6 * EAR_MAX]; size_t n = 0;
  Preferences p; p.begin("bridge", true);
  if (p.isKey("earmacs")) n = p.getBytes("earmacs", b, sizeof b);
  else if (p.isKey("earmac") && p.getBytes("earmac", b, 6) == 6) n = 6;   // paired before 1.34: one ear
  p.end();
  for (int i = 0; i < EAR_MAX; i++) {
    ears[i] = Ear();
    if ((size_t)(i + 1) * 6 <= n) { ears[i].used = true; memcpy(ears[i].mac, b + 6 * i, 6); earNameLoad(ears[i]); }
  }
  earPaired = earCount() > 0;
}
// a newly paired ear takes a free place; -1 when all EAR_MAX are taken
static int earAdd(const uint8_t *mac) {
  for (int i = 0; i < EAR_MAX; i++) if (!ears[i].used) {
    ears[i] = Ear(); ears[i].used = true; memcpy(ears[i].mac, mac, 6);
    earNameLoad(ears[i]);   // a board named before gets its name back
    earsSave();
    return i;
  }
  return -1;
}

struct EarMsg { uint8_t mac[6]; uint8_t len; char d[251]; };
extern int earUpdState;

// ---- a PC on the home network that turns the ear's recordings into text more accurately (the BTL Voice Helper in
// pc-helper/, which runs Whisper). Off until its address is set on the voice page. Only while the PC answers, the ears
// are asked (the "1" in "BTLA1") to send their recordings along with their own words; the words are printed as before
// whenever anything goes wrong. A task of its own talks to the PC, so printing and the web page never wait for it.
static AudSlot aud;
static portMUX_TYPE audMux = portMUX_INITIALIZER_UNLOCKED;   // pieces arrive in the radio's task
static volatile uint32_t pcIp = 0;     // the PC's address, 0 = off
static volatile uint16_t pcPort = 8090;
static volatile bool pcUp = false;     // it answered last time
static TaskHandle_t pcTask = nullptr;
static String audEarText, audBy, audFrom;       // the ear's own words for the recording at the PC
static std::string pcSaid; static const char *pcErr = nullptr; static uint32_t pcMs = 0;   // the PC's answer (valid in AUD_DONE)

static String pcText() { return pcIp ? IPAddress(pcIp).toString() + ":" + String(pcPort) : String(""); }
static bool homeAddress(const IPAddress &ip) { return ip[0] == 10 || (ip[0] == 192 && ip[1] == 168) || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31); }

// Is something answering there? (whisper-server shows a page at /)
static bool pcProbe() {
  WiFiClient cl;
  if (!cl.connect(IPAddress(pcIp), pcPort, 1500)) return false;
  cl.print("GET / HTTP/1.0\r\nHost: btl\r\nConnection: close\r\n\r\n");
  uint32_t t0 = millis(); String l;
  while (millis() - t0 < 3000 && l.length() < 32) {
    if (cl.available()) { char c = cl.read(); if (c == '\n') break; l += c; } else if (!cl.connected()) break; else delay(5);
  }
  cl.stop();
  return l.startsWith("HTTP/") && l.indexOf(" 200") > 0;
}
// Sends the recording as a WAV file and reads the answer. nullptr = got one (its status is in code), else what went wrong.
// silent = send a moment of quiet instead (to try a key out).
static const char *sendRecording(Client &cl, const String &host, const char *path, const String &auth, const char *const *fields, bool silent, int &code, std::string &body) {
  const char *B = "----btlvoice7f3a";
  String head;
  for (; *fields; fields += 2) head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"" + fields[0] + "\"\r\n\r\n" + fields[1] + "\r\n";
  head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  String tail = String("\r\n--") + B + "--\r\n";
  const uint32_t n = silent ? 0 : aud.samples, pad = n < 19200 ? max((uint32_t)4800, 24000 - n) : 4800;   // quiet at the end; Whisper dislikes very short files
  const uint32_t data = (n + pad) * 2;
  uint8_t h[44];
  auto w32 = [&](int o, uint32_t v) { h[o] = v; h[o + 1] = v >> 8; h[o + 2] = v >> 16; h[o + 3] = v >> 24; };
  memcpy(h, "RIFF", 4); w32(4, 36 + data); memcpy(h + 8, "WAVEfmt ", 8); w32(16, 16); h[20] = 1; h[21] = 0; h[22] = 1; h[23] = 0;
  w32(24, 16000); w32(28, 32000); h[32] = 2; h[33] = 0; h[34] = 16; h[35] = 0; memcpy(h + 36, "data", 4); w32(40, data);
  cl.print(String("POST ") + path + " HTTP/1.1\r\nHost: " + host + "\r\nUser-Agent: BTL-Print-Bridge\r\nConnection: close\r\n" + (auth.length() ? "Authorization: Bearer " + auth + "\r\n" : String("")) +
           "Content-Type: multipart/form-data; boundary=" + B + "\r\nContent-Length: " + String(head.length() + 44 + data + tail.length()) + "\r\n\r\n");
  cl.print(head); cl.write(h, 44);
  static int16_t pcm[1024];
  btl_adpcm_t st = {0, 0};
  for (uint32_t o = 0; o < n + pad; ) {
    int k = 1024;
    if (o < n) { if (n - o < 1024) k = n - o; btl_adpcm_decode(&st, aud.buf + o / 2, k, pcm); }   // o is always even here
    else { if (n + pad - o < 1024) k = n + pad - o; memset(pcm, 0, sizeof pcm); }
    if (cl.write((const uint8_t *)pcm, k * 2) != (size_t)k * 2) { cl.stop(); return "stopped taking the recording"; }
    o += k;
  }
  cl.print(tail);
  std::string r;
  const uint32_t t0 = millis();
  bool done = false;
  while (millis() - t0 < 15000 && r.size() < 16384 && !done) {
    int a = cl.available();
    if (a > 0) {
      uint8_t b[256]; int k = cl.read(b, min(a, (int)sizeof b)); if (k > 0) r.append((char *)b, k);
      if (cl.available() <= 0) done = httpAnswer(r, false, code, body);
    } else if (!cl.connected()) { done = httpAnswer(r, true, code, body); break; }
    else delay(5);
  }
  cl.stop();
  if (r.empty()) return "took too long";
  return done ? nullptr : "sent something unexpected";
}
static String pcErrText;
static const char *pcTranscribe(std::string &said) {
  WiFiClient cl;
  if (!cl.connect(IPAddress(pcIp), pcPort, 2000)) return "The PC didn't answer";
  cl.setNoDelay(true);
  static const char *const F[] = {"response_format", "json", "temperature", "0.0", nullptr};
  int code = 0; std::string body;
  const char *e = sendRecording(cl, pcText(), "/inference", "", F, false, code, body);
  if (!e && (code != 200 || !voicePcText(body, said))) e = "sent something unexpected";
  if (!e) return nullptr;
  pcErrText = String("The PC ") + e;
  return pcErrText.c_str();
}

// ---- an online speech service instead of (or as well as) a PC (1.39.0). Off until someone picks one on the voice page
// and gives it their own key: from then on recordings go to that company when no PC of theirs is answering. The
// connection is checked against the usual certificate authorities, because the key and a voice go over it.
struct OnlineSvc { const char *name, *host, *path; const char *fields[9]; };
static const OnlineSvc ONLINE[] = {
  {"", "", "", {nullptr}},
  {"Cohere", "api.cohere.com", "/v2/audio/transcriptions", {"model", "cohere-transcribe-2.0", "language", "en", nullptr}},
  {"Groq", "api.groq.com", "/openai/v1/audio/transcriptions", {"model", "whisper-large-v3", "language", "en", "response_format", "json", "temperature", "0", nullptr}},
};
#define ONLINE_COUNT ((int)(sizeof ONLINE / sizeof ONLINE[0]))
extern const uint8_t caBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t caBundleEnd[] asm("_binary_x509_crt_bundle_end");
static volatile int onSvc = 0;                   // 0 = off, else its number in ONLINE
static volatile bool onRefused = false, onTry = false, onWarm = false;   // key refused / try the key out / connect ahead
static volatile uint32_t onPause = 0;            // asked to slow down: not before this time (0 = fine)
static String onKey;                             // only changed while onSvc is 0 and the task isn't using it (onBusy)
static volatile bool onBusy = false;
static char onNote[120] = "";                    // how the last use went, for the voice page
static WiFiClientSecure *onCl = nullptr; static uint32_t onClAt = 0;
static bool onlineReady() { return onSvc && !onRefused && WiFi.status() == WL_CONNECTED && (!onPause || (int32_t)(millis() - onPause) >= 0); }

static bool onConnect() {
  if (onCl && onCl->connected() && millis() - onClAt < 15000) return true;
  delete onCl; onCl = new WiFiClientSecure();
  onCl->setCACertBundle(caBundleStart, caBundleEnd - caBundleStart);
  onCl->setHandshakeTimeout(10); onCl->setTimeout(10000);
  onClAt = millis();
  if (onCl->connect(ONLINE[onSvc].host, 443, 6000)) return true;
  char why[80] = ""; onCl->lastError(why, sizeof why);
  char b[150]; snprintf(b, sizeof b, "Voice: no connection to %s (%s, %u bytes free)", ONLINE[onSvc].name, why, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL)); logNote(b);
  delete onCl; onCl = nullptr;
  return false;
}
static const char *onTranscribe(std::string &said, bool silent) {
  static String err;
  int v = onSvc; if (!v) return "Online speech is off";
  const OnlineSvc &o = ONLINE[v];
  int code = 0; std::string body; const char *e = "can't be reached";
  if (onConnect()) { e = sendRecording(*onCl, o.host, o.path, onKey, o.fields, silent, code, body); delete onCl; onCl = nullptr; }
  if (!e && code == 200 && !voicePcText(body, said)) e = "sent something unexpected";
  if (!e && code != 200) {
    if (code == 401 || code == 403) { onRefused = true; e = "refused the key"; }
    else if (code == 429) { onPause = (millis() + 60000) | 1; e = "says the free limit is used up for now"; }
    else e = "has a problem";
    std::string m; plainLetters(body.substr(0, 100), m);
    char b[170]; snprintf(b, sizeof b, "Voice: %s answered %d: %s", o.name, code, m.c_str()); logNote(b);
  }
  if (!e) { onPause = 0; snprintf(onNote, sizeof onNote, "%s is working.", o.name); return nullptr; }
  err = String(o.name) + " " + e;
  snprintf(onNote, sizeof onNote, "%s.%s", err.c_str(), onRefused ? " Check the key and save it again." : code == 429 ? " It tries again in a minute." : "");
  return err.c_str();
}
static const char *pcWho = "";      // who made the text in pcSaid
static void pcTaskRun(void *) {
  uint32_t failed = 0, probeAt = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(pcUp ? 30000 : 10000));
    if (aud.state == AUD_AT_PC) {
      uint32_t t0 = millis();
      pcErr = "Nothing could be reached";
      if (pcUp && pcIp) { pcWho = "the PC"; pcErr = pcTranscribe(pcSaid); if (pcErr) pcUp = false; }
      if (pcErr) { onBusy = true; if (onlineReady()) { pcWho = ONLINE[onSvc].name; t0 = millis(); pcErr = onTranscribe(pcSaid, false); } onBusy = false; }
      pcMs = millis() - t0;
      aud.state = AUD_DONE;
      continue;
    }
    if (onWarm) { onWarm = false; onBusy = true; if (onlineReady()) onConnect(); onBusy = false; continue; }   // a recording is on its way: the slow start of the connection happens meanwhile
    if (onTry) { onTry = false; onBusy = true; if (onSvc) { std::string t; onTranscribe(t, true); } onBusy = false; }
    if (onCl && millis() - onClAt > 20000) { delete onCl; onCl = nullptr; }
    if (!pcIp || WiFi.status() != WL_CONNECTED) { pcUp = false; continue; }
    if (probeAt && millis() - probeAt < 3000) continue;
    probeAt = millis();
    bool ok = pcProbe();
    failed = ok ? 0 : failed + 1;
    if (ok) pcUp = true; else if (failed >= 2 || !pcUp) pcUp = false;   // one missed look can be a busy PC
  }
}
static void speechTask() {
  if (!aud.buf) aud.buf = (uint8_t *)ps_malloc(AUD_MAX_BYTES);
  if (!pcTask) xTaskCreatePinnedToCore(pcTaskRun, "voicepc", 12288, nullptr, 1, &pcTask, 0);
}
// Picks the online service (0 = off). Each service keeps its own key; an empty key = the one saved before.
static const char *onlineSet(int v, String key) {
  key.trim();
  if (v < 0 || v >= ONLINE_COUNT) return "pick a service from the list";
  if (key.length() && !goodKey(key.c_str())) return "that doesn't look like a key: copy it again, without spaces";
  Preferences p; p.begin("bridge", false);
  String slot = "vkey" + String(v);
  if (v && !key.length()) key = p.getString(slot.c_str(), "");
  if (v && !key.length()) { p.end(); return "paste your key first"; }
  onSvc = 0;
  for (int i = 0; i < 400 && onBusy; i++) { delay(50); feedDogs(); }     // never change a key while it's being used
  if (onBusy) { p.end(); return "busy, try again in a moment"; }
  if (v) p.putString(slot.c_str(), key);
  p.putInt("vonline", v); p.end();
  onKey = v ? key : String(""); onRefused = false; onPause = 0; snprintf(onNote, sizeof onNote, v ? "Trying the key..." : "");
  if (v) { speechTask(); onTry = true; onSvc = v; xTaskNotifyGive(pcTask); }
  logEvent(v ? String("Voice: online speech turned on (") + ONLINE[v].name + ")" : String("Voice: online speech turned off"));
  return nullptr;
}
static void onlineForget(int v) { if (v < 1 || v >= ONLINE_COUNT) return; if (onSvc == v) onlineSet(0, ""); Preferences p; p.begin("bridge", false); p.remove(("vkey" + String(v)).c_str()); p.end(); }
// "192.168.1.20" or "192.168.1.20:8090", empty = off. Home network addresses only.
static bool pcSet(String v, bool save) {
  v.trim(); if (v.startsWith("http://")) v = v.substring(7); while (v.endsWith("/")) v.remove(v.length() - 1);
  uint32_t ip = 0; int port = 8090;
  if (v.length()) {
    int c = v.indexOf(':'); if (c >= 0) { port = v.substring(c + 1).toInt(); v = v.substring(0, c); }
    IPAddress a; if (!a.fromString(v) || !homeAddress(a) || port < 1 || port > 65535) return false;
    ip = (uint32_t)a;
  }
  if (ip) speechTask();
  bool changed = ip != pcIp || port != pcPort;
  if (changed) { pcIp = 0; pcUp = false; pcPort = port; pcIp = ip; }
  if (save && changed) { Preferences p; p.begin("bridge", false); p.putString("vpc", pcText()); p.end(); logEvent(ip ? "Voice: PC helper set to " + pcText() : String("Voice: PC helper turned off")); }
  if (pcTask) xTaskNotifyGive(pcTask);   // look for it right away
  return true;
}
static String onlineKeys() {   // which services have a key saved (never the keys themselves)
  static uint32_t at = 0; static int was = -1; static String s;
  if (at && millis() - at < 5000 && was == onSvc) return s;
  at = millis() | 1; was = onSvc; s = "";
  Preferences p; p.begin("bridge", true);
  for (int i = 1; i < ONLINE_COUNT; i++) if (p.isKey(("vkey" + String(i)).c_str())) s += (s.length() ? "," : "") + String(i);
  p.end(); return s;
}
static const char *earHello() { return (pcUp || onlineReady()) && !setupMode ? "BTLA1" : "BTLA0"; }

// messages about a recording; true when the message was one of these
static bool audMessage(const EarMsg &m, int ei) {
  if (m.d[3] != 'W' && m.d[3] != 'Z') return false;
  uint8_t out[230]; int n = 5;
  if (m.d[3] == 'W') {
    bool ok = (pcUp || onlineReady()) && !(earUpdState >= 1 && earUpdState <= 3);
    portENTER_CRITICAL(&audMux);
    ok = ok && aud.offer(m.mac, (const uint8_t *)m.d, m.len, millis());
    portEXIT_CRITICAL(&audMux);
    if (ok && !pcUp && pcTask) { onWarm = true; xTaskNotifyGive(pcTask); }
    memcpy(out, ok ? "BTLG" : "BTLN", 4); out[4] = m.d[4];
  } else {
    portENTER_CRITICAL(&audMux);
    n = aud.finish(m.mac, (const uint8_t *)m.d, m.len, millis(), out);
    portEXIT_CRITICAL(&audMux);
  }
  esp_now_send(ears[ei].mac, out, n);
  return true;
}
// The ear's words arrived. If its recording did too, the PC gets it and the words wait; false = print the words now.
static bool audToPc(const Ear &e, const String &words, const String &by) {
  if (aud.state != AUD_GETTING && aud.state != AUD_READY) return false;
  if (memcmp(aud.mac, e.mac, 6)) return false;
  if (aud.state != AUD_READY || millis() - aud.at > 5000 || !pcTask) { aud.state = AUD_FREE; return false; }
  audEarText = words; audEarText.trim(); audBy = by; audFrom = macText(e.mac);
  aud.state = AUD_AT_PC;
  xTaskNotifyGive(pcTask);
  return true;
}
static void servicePc() {
  static bool wasUp = false, wasReady = false;
  bool ready = pcUp || onlineReady(), tell = ready != wasReady;
  wasReady = ready;
  if (pcUp != wasUp) {
    wasUp = pcUp;
    if (pcIp) logEvent(wasUp ? "Voice: the PC helper at " + pcText() + " is answering: it turns the recordings into text" : "Voice: the PC helper doesn't answer: labels use " + String(onSvc ? ONLINE[onSvc].name : "the ear's own words"));
  }
  if (tell) {
    for (Ear &e : ears) if (e.used && esp_now_is_peer_exist(e.mac)) esp_now_send(e.mac, (const uint8_t *)earHello(), 5);   // else they hear it at their next check-in
  }
  if (aud.state != AUD_DONE) return;
  voiceFrom = audFrom;
  if (!pcErr && pcSaid.length()) {
    voiceBy = audBy + ", by " + pcWho;
    voiceDeliver(String(pcSaid.c_str()), "The ear itself heard \"" + audEarText + "\". That took " + String(pcMs / 1000.0f, 1) + " s.");
  } else {
    voiceBy = audBy;
    voiceDeliver(audEarText, pcErr ? String(pcErr) + ", so these are the ear's own words." : String("It heard no words, so these are the ear's own."));
  }
  aud.state = AUD_FREE;
}

static void earHandle(const String &l, const char *how, int ei) {   // ei: which paired ear, -1 = the wired one
  Ear *e = ei >= 0 ? &ears[ei] : nullptr;
  if (!earSeen) { earSeen = true; logEvent(String("Ear board connected (") + how + ")"); }
  if (l.startsWith("BTLL")) {
    if (e) { e->listening = true; e->listenAt = millis(); } else { wireListening = true; wireListenAt = millis(); }
  } else if (l.startsWith("BTLV")) {
    if (e) e->listening = false; else wireListening = false;
    // say which ear when there's more than one to tell apart, or it has a name
    voiceBy = String(how) + (e && (e->name.length() || earCount() > 1) ? ", " + earShort(*e) : String(""));
    voiceFrom = e ? macText(e->mac) : String("");
    String t = l.substring(4);
    if (e && audToPc(*e, t, voiceBy)) { earListenRefresh(); return; }   // the PC has the recording: its text prints instead
    voiceDeliver(t);
  } else if (l.startsWith("BTLE")) {
    String s = l.substring(4); s.trim(); if (s.length() > 80) s = s.substring(0, 80);
    if (e) e->status = s; else wireStatus = s;
    logEvent("Ear board" + (e && (e->name.length() || earCount() > 1) ? " " + earShort(*e) : String("")) + ": " + s);
  }
  earListenRefresh();
}

static QueueHandle_t earQ = nullptr;
static void onEarNow(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (!earQ || len < 4 || memcmp(data, "BTL", 3)) return;
  if (data[3] == 'S') { portENTER_CRITICAL(&audMux); aud.piece(info->src_addr, data, len, millis()); portEXIT_CRITICAL(&audMux); return; }   // a piece of a recording
  EarMsg m; memcpy(m.mac, info->src_addr, 6); m.len = len > 250 ? 250 : len; memcpy(m.d, data, m.len); m.d[m.len] = 0;
  xQueueSend(earQ, &m, 0);
}
// ---- updating an ear board over the air. The voice page's browser downloads the ear's program from its install
// site and uploads it here (/ear-update?ear=<address>); the bridge then passes it to that ear in 240-byte pieces,
// one at a time, each answered by the ear with the next offset it wants ("BTLK"), so a lost piece is simply sent
// again. The ear checks the whole image before switching to it, and goes back to the old one if the new one
// doesn't start. One ear is updated at a time. Print jobs keep their priority: a job holds up the loop, and the
// ear just waits for the next piece.
#define EAR_UPD_FILE "/ear-update.bin"
#define EAR_UPD_PIECE 240
int earUpdState = 0;               // 0 idle, 1 ear getting ready, 2 sending, 3 finishing, 4 done, 5 failed
String earUpdMsg;
static int earUpdEar = -1;         // which ear the running (or last) update is for
static uint8_t earUpdMac[6];       // its address (kept for the page after the ear is forgotten)
static File earUpdF;
static uint32_t earUpdSize = 0, earUpdOff = 0, earUpdSentAt = 0;
static int earUpdTries = 0;
static void earUpdSend(char tag, uint32_t v, bool withData) {
  uint8_t b[8 + EAR_UPD_PIECE];
  b[0] = 'B'; b[1] = 'T'; b[2] = 'L'; b[3] = tag; memcpy(b + 4, &v, 4);
  int n = 8;
  if (withData) { earUpdF.seek(v); n += earUpdF.read(b + 8, min((uint32_t)EAR_UPD_PIECE, earUpdSize - v)); }
  esp_now_send(earUpdMac, b, tag == 'F' ? 4 : n);
  earUpdSentAt = millis();
}
static void earUpdEnd(int state, const String &msg) {
  earUpdState = state; earUpdMsg = msg;
  if (earUpdF) earUpdF.close();
  FFat.remove(EAR_UPD_FILE);
  logEvent("Ear update: " + msg);
}
static void earUpdNext() {   // send the piece the ear asked for, or "finished" once it has everything
  if (earUpdOff >= earUpdSize) { earUpdState = 3; earUpdSend('F', 0, false); }
  else { earUpdState = 2; earUpdSend('D', earUpdOff, true); }
}
// replies from the ear ei; true when the message was one of these
static bool earUpdReply(const EarMsg &m, int ei) {
  if (m.len >= 5 && !memcmp(m.d, "BTLI ", 5)) {
    String v = String(m.d + 5); v.trim();
    if (v.length() && v.length() < 48 && v != ears[ei].version) { ears[ei].version = v; logEvent("Ear board " + earShort(ears[ei]) + " firmware: " + v); }
    return true;
  }
  if (m.len < 8 || memcmp(m.d, "BTL", 3) || !strchr("KOX", m.d[3])) return false;
  if (ei != earUpdEar) return true;   // an answer from an ear that isn't being updated: nothing to do with it
  uint32_t v; memcpy(&v, m.d + 4, 4);
  if (m.d[3] == 'K' && (earUpdState == 1 || earUpdState == 2 || earUpdState == 3)) { earUpdOff = v; earUpdTries = 0; earUpdNext(); }
  else if (m.d[3] == 'O' && earUpdState == 3) { ears[ei].version = ""; earUpdEnd(4, "installed; the ear board is restarting with it"); }
  else if (m.d[3] == 'X' && earUpdState >= 1 && earUpdState <= 3) {
    String why = String(m.d + 8).substring(0, 64);
    earUpdEnd(5, "the ear board refused it (" + why + ")");
  }
  return true;
}
static void earUpdService() {
  if (earUpdState < 1 || earUpdState > 3) return;
  uint32_t wait = earUpdState == 1 ? 25000 : 400;   // getting ready erases flash: a few seconds
  if (millis() - earUpdSentAt < wait) return;
  if (++earUpdTries > (earUpdState == 1 ? 3 : 60)) { earUpdEnd(5, "the ear board stopped answering (press its record key to wake it, then try again)"); return; }
  if (earUpdState == 1) earUpdSend('U', earUpdSize, false); else earUpdNext();
}
// upload from the voice page
static String earUpdErr;
static size_t earUpdGot = 0;
void handleEarUpdUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) {
    earUpdErr = ""; earUpdGot = 0;
    if (earUpdState >= 1 && earUpdState <= 3) { earUpdErr = "an update is already running"; return; }
    if (!fsReady) { earUpdErr = "the bridge's storage isn't ready"; return; }
    FFat.remove(EAR_UPD_FILE);
    earUpdF = FFat.open(EAR_UPD_FILE, FILE_WRITE);
    if (!earUpdF) earUpdErr = "couldn't save the file on the bridge";
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (earUpdErr.length() || !earUpdF) return;
    if (earUpdGot == 0) {   // an ESP32 program starts with 0xE9 and has the app-description magic at byte 32
      bool okImg = u.currentSize >= 36 && u.buf[0] == 0xE9 && u.buf[32] == 0x32 && u.buf[33] == 0x54 && u.buf[34] == 0xCD && u.buf[35] == 0xAB;
      if (!okImg) { earUpdErr = "that isn't an ear board program file"; return; }
    }
    if (FFat.freeBytes() < u.currentSize + 32768) { earUpdErr = "not enough room on the bridge (delete a saved flier?)"; return; }
    feedDogs();
    if (earUpdF.write(u.buf, u.currentSize) != u.currentSize) earUpdErr = "couldn't save the file on the bridge";
    earUpdGot += u.currentSize;
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    earUpdErr = "upload interrupted";
  }
}
void handleEarUpdDone() {
  if (earUpdF) earUpdF.close();
  // which ear: ?ear=<address>, or the one heard from last when the page didn't say
  int ei = web.hasArg("ear") ? earFindText(web.arg("ear")) : earNewest();
  if (!earUpdErr.length()) {
    if (ei < 0) earUpdErr = web.hasArg("ear") ? "that ear board isn't paired with this bridge" : "no ear board is paired";
    else if (!esp_now_is_peer_exist(ears[ei].mac)) earUpdErr = "the ear board isn't connected: press its record key to wake it";
    else if (!ears[ei].heardAt || millis() - ears[ei].heardAt > 90000) earUpdErr = "the ear board is dozing: press its record key once to wake it, then try again";
  }
  if (earUpdErr.length()) { FFat.remove(EAR_UPD_FILE); logEvent("Ear update not started: " + earUpdErr); web.send(400, "text/plain", earUpdErr); return; }
  earUpdEar = ei; memcpy(earUpdMac, ears[ei].mac, 6);
  earUpdF = FFat.open(EAR_UPD_FILE, FILE_READ);
  earUpdSize = earUpdF ? earUpdF.size() : 0;
  if (earUpdSize < 1024) { earUpdEnd(5, "the file was empty"); web.send(400, "text/plain", earUpdMsg); return; }
  earUpdOff = 0; earUpdTries = 0; earUpdMsg = "";
  earUpdState = 1;
  earUpdSend('U', earUpdSize, false);
  logEvent("Ear update: sending " + String(earUpdSize / 1024) + " KB to the ear board " + earShort(ears[ei]));
  web.send(200, "text/plain", "started");
}

void startEarLink() {
  Serial1.begin(115200, SERIAL_8N1, EAR_RX_PIN, -1);   // the wired ear board's text
  Preferences p; p.begin("bridge", true);
  cfgVoicePrint = p.getBool("vprint", true); cfgVoiceFlip = p.getBool("vflip", false); cfgVoiceDigits = p.getBool("vdigits", true); cfgVoiceW = p.getFloat("vw", 1.0f); cfgVoiceH = p.getFloat("vh", 1.0f);
  String pc = p.getString("vpc", "");
  int on = p.getInt("vonline", 0); if (on < 0 || on >= ONLINE_COUNT) on = 0;
  String okey = on ? p.getString(("vkey" + String(on)).c_str(), "") : String(""); p.end();
  if (on && goodKey(okey.c_str())) { onKey = okey; speechTask(); onSvc = on; }
  if (pc.length()) pcSet(pc, false);
  earsLoad();
  if (esp_now_init() != ESP_OK) { logNote("Voice: the over-the-air ear link didn't start"); return; }
  earQ = xQueueCreate(8, sizeof(EarMsg));
  esp_now_register_recv_cb(onEarNow);
  for (Ear &e : ears) if (e.used) logNote(("Voice: listening for the ear board " + earLabel(e)).c_str());
}
static void earForget(int ei) {
  Ear &e = ears[ei];
  if (ei == earUpdEar && earUpdState >= 1 && earUpdState <= 3) earUpdEnd(5, "that ear board was forgotten");
  if (esp_now_is_peer_exist(e.mac)) esp_now_del_peer(e.mac);
  logEvent("Voice: ear board " + earLabel(e) + " forgotten");
  e = Ear();
  earsSave();
  if (!earPaired) earSeen = false;
  earListenRefresh();
}
static void earNowService() {
  EarMsg m;
  while (earQ && xQueueReceive(earQ, &m, 0) == pdTRUE) {
    int ei = earFind(m.mac);
    // While pairing is on, any message from an ear that isn't paired yet pairs it, not only its "hello" (BTLH): an
    // ear that still thinks it has a bridge says hello only every 30 s, but a press of its record key is sent at once.
    if (ei < 0 && earPairUntil && millis() < earPairUntil) {
      ei = earAdd(m.mac);
      if (ei >= 0) { earPairUntil = 0; logEvent("Voice: paired with the ear board " + earLabel(ears[ei])); }
    }
    if (ei < 0) {
      if (earPaired && millis() - earStrangerLog > 600000) { earStrangerLog = millis(); logEvent("Voice: ignored an ear board that isn't paired with this bridge (" + macText(m.mac) + "): tap Pair on the voice page to add it"); }
      continue;
    }
    Ear &e = ears[ei];
    e.heardAt = millis();
    if (earUpdReply(m, ei) || audMessage(m, ei)) continue;
    if (!memcmp(m.d, "BTLH", 4)) {
      // Answer on the radio that's up: the home Wi-Fi one, or the hotspot one when it's away from home (setup mode)
      wifi_interface_t ifx = (WiFi.getMode() & WIFI_MODE_STA) && !setupMode ? WIFI_IF_STA : WIFI_IF_AP;
      esp_now_peer_info_t cur = {};
      if (esp_now_get_peer(e.mac, &cur) == ESP_OK && cur.ifidx != ifx) esp_now_del_peer(e.mac);
      if (!esp_now_is_peer_exist(e.mac)) {
        esp_now_peer_info_t pi = {}; memcpy(pi.peer_addr, e.mac, 6); pi.channel = 0; pi.ifidx = ifx; pi.encrypt = false;
        esp_now_add_peer(&pi);
      }
      esp_now_send(e.mac, (const uint8_t *)earHello(), 5);
      // older ear firmware never says which version it is; ask now and then (it answers only if it can update)
      if (!e.version.length() && !(earUpdState >= 1 && earUpdState <= 3) && millis() - e.queryAt > 60000) { e.queryAt = millis(); esp_now_send(e.mac, (const uint8_t *)"BTLQ", 4); }
      continue;
    }
    earHandle(String(m.d), "over the air", ei);
  }
}
void serviceEar() {
  for (Ear &e : ears) if (e.used && e.listening && millis() - e.listenAt > 30000) e.listening = false;
  if (wireListening && millis() - wireListenAt > 30000) wireListening = false;
  earListenRefresh();
  if (earPairUntil && millis() > earPairUntil) { earPairUntil = 0; logEvent("Voice: no new ear board called while pairing was on"); }
  earNowService();
  servicePc();
  earUpdService();
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == '\r') continue;
    if (c != '\n') { if (earLine.length() < 600) earLine += c; continue; }
    String l = earLine; earLine = "";
    if (l.startsWith("BTL")) earHandle(l, "by wire", -1);
  }
}

// Lets a page on another bridge (the Compare page) read this one. Only http pages on the home network are let in:
// a .local name or a private address, so an internet site open in the same browser can't read what was heard.
static void allowHomeOrigin() {
  String o = web.header("Origin");
  if (!o.startsWith("http://")) return;
  String h = o.substring(7); int c = h.indexOf(':'); if (c >= 0) h = h.substring(0, c);
  IPAddress ip; bool priv = false;
  if (ip.fromString(h)) priv = ip[0] == 10 || (ip[0] == 192 && ip[1] == 168) || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31);
  if (priv || h.endsWith(".local")) web.sendHeader("Access-Control-Allow-Origin", o);
}
void handleVoiceJson() {
  allowHomeOrigin();
  int ni = earNewest(); Ear *n = ni >= 0 ? &ears[ni] : nullptr;   // "the" ear, for pages that know only one
  String j = "{\"seq\":" + String(voiceSeq) + ",\"text\":\"" + jsonEsc(voiceText) + "\",\"note\":\"" + jsonEsc(voiceNote) + "\",\"printed\":" + (voicePrinted ? "true" : "false") +
             ",\"listening\":" + (earListening ? "true" : "false") + ",\"ear\":" + (earSeen ? "true" : "false") + ",\"by\":\"" + jsonEsc(voiceBy) + "\",\"from\":\"" + voiceFrom + "\"" +
             ",\"print\":" + (cfgVoicePrint ? "true" : "false") + ",\"flip\":" + (cfgVoiceFlip ? "true" : "false") + ",\"digits\":" + (cfgVoiceDigits ? "true" : "false") + ",\"w\":" + String(cfgVoiceW, 2) + ",\"h\":" + String(cfgVoiceH, 2) + ",\"printer\":" + (printerReady ? "true" : "false") +
             ",\"earmac\":\"" + (n ? macText(n->mac) : String("")) + "\",\"earname\":\"" + jsonEsc(n ? n->name : String("")) + "\",\"pairing\":" + String(earPairUntil > millis() ? (earPairUntil - millis()) / 1000 : 0) +
             ",\"status\":\"" + jsonEsc(n ? n->status : wireStatus) + "\",\"heard\":" + String(n && n->heardAt ? (int)((millis() - n->heardAt) / 1000) : -1) +
             ",\"name\":\"" + jsonEsc(hostName) + "\",\"earver\":\"" + jsonEsc(n ? n->version : String("")) + "\",\"upd\":" + String(earUpdState) + ",\"updmsg\":\"" + jsonEsc(earUpdMsg) + "\",\"updpct\":" +
             String(earUpdSize ? (int)(100ULL * earUpdOff / earUpdSize) : 0) + ",\"updear\":\"" + (earUpdEar >= 0 ? macText(earUpdMac) : String("")) + "\"" +
             ",\"pc\":\"" + pcText() + "\",\"pcup\":" + (pcUp ? "true" : "false") + ",\"online\":" + String(onSvc) + ",\"onkeys\":[" + onlineKeys() + "],\"onnote\":\"" + jsonEsc(String(onNote)) + "\",\"wire\":\"" + jsonEsc(wireStatus) + "\",\"earmax\":" + String(EAR_MAX) + ",\"ears\":[";
  bool first = true;
  for (Ear &e : ears) if (e.used) {
    j += String(first ? "" : ",") + "{\"mac\":\"" + macText(e.mac) + "\",\"name\":\"" + jsonEsc(e.name) + "\",\"ver\":\"" + jsonEsc(e.version) + "\",\"status\":\"" + jsonEsc(e.status) +
         "\",\"heard\":" + String(e.heardAt ? (int)((millis() - e.heardAt) / 1000) : -1) + ",\"listening\":" + (e.listening ? "true" : "false") + "}";
    first = false;
  }
  j += "],\"recent\":[";   // the last few results, oldest first
  first = true;
  for (uint32_t s = voiceSeq >= VOICE_RECENT ? voiceSeq - VOICE_RECENT + 1 : 1; s <= voiceSeq; s++) {
    VoiceHit &h = voiceRecent[s % VOICE_RECENT];
    if (h.seq != s) continue;
    j += String(first ? "" : ",") + "{\"seq\":" + String(h.seq) + ",\"text\":\"" + jsonEsc(h.text) + "\",\"note\":\"" + jsonEsc(h.note) + "\",\"by\":\"" + jsonEsc(h.by) + "\",\"from\":\"" + h.from + "\",\"printed\":" + (h.printed ? "true" : "false") + "}";
    first = false;
  }
  j += "]}";
  web.send(200, "application/json", j);
}
void handleVoiceSet() {
  Preferences p; p.begin("bridge", false);
  if (web.hasArg("print")) { cfgVoicePrint = web.arg("print") == "1"; p.putBool("vprint", cfgVoicePrint); }
  if (web.hasArg("flip")) { cfgVoiceFlip = web.arg("flip") == "1"; p.putBool("vflip", cfgVoiceFlip); }
  if (web.hasArg("digits")) { cfgVoiceDigits = web.arg("digits") == "1"; p.putBool("vdigits", cfgVoiceDigits); }
  if (web.hasArg("w")) { float v = web.arg("w").toFloat(); if (v >= 0.4f && v <= 4.1f) { cfgVoiceW = v; p.putFloat("vw", v); } }
  if (web.hasArg("h")) { float v = web.arg("h").toFloat(); if (v >= 0.4f && v <= 12.0f) { cfgVoiceH = v; p.putFloat("vh", v); } }
  p.end();
  if (web.hasArg("pc") && !pcSet(web.arg("pc"), true)) { web.send(400, "text/plain", "type the PC's home network address, for example 192.168.1.20 (or leave it empty to turn this off)"); return; }
  // ?ear=<address> says which ear; without it, the one heard from last
  if (web.hasArg("earname")) { int ei = web.hasArg("ear") ? earFindText(web.arg("ear")) : earNewest(); if (ei >= 0) earNameSave(ears[ei], web.arg("earname")); }
  if (web.hasArg("forgetear")) { int ei = earFindText(web.arg("forgetear")); if (ei >= 0) earForget(ei); }
  if (web.hasArg("pair")) {
    if (earCount() >= EAR_MAX) { web.send(400, "text/plain", "this bridge already has " + String(EAR_MAX) + " ear boards: forget one first"); return; }
    earPairUntil = millis() + 5 * 60000UL; logEvent("Voice: pairing on for 5 minutes: press the new ear board's record key");
  }
  web.send(200, "text/plain", "ok");
}

const char VOICE_PAGE[] PROGMEM = R"HTML(<div class=card><b>Voice labels</b> <small>(needs an ear board: see <a href="https://github.com/BTLtech1/esp32-label-printer-bridge#voice-labels-optional" target=_blank>how to make one</a>)</small><br>
<small>Hold an ear board's record key (or <b>BOOT</b>), say the label, let go. What it heard shows here, and it prints at the label size below.</small>
<div style="margin-top:12px"><b>Ear boards</b> <small id=ec>checking...</small> <button id=emp type=button style="display:none">Pair an ear</button><br><small id=epm></small></div>
<div id=el></div>
<div style="margin-top:10px;padding-top:10px;border-top:1px solid #444"><small id=es></small></div>
<label style="display:block;margin-top:6px;font-weight:400"><input type=checkbox id=vp> Print what it hears</label>
<label style="display:block;margin-top:6px;font-weight:400"><input type=checkbox id=vd> Write numbers as digits (12, not twelve)</label>
<div style="margin-top:10px"><small>Labels print at <b id=vsz>...</b>. Change it under <a href="/#lsize">Label size</a> on the bridge's main page (it's shared with the button labels).</small></div>
<div style="margin-top:8px"><small>To change an ear's speech model, plug the ear into a computer by USB and install from <a href="https://btltech1.github.io/btl-ear/" target=_blank>the ear install page</a> (it has both models). Updating an ear here keeps the model it has.</small></div>
<div style="margin-top:12px;padding-top:10px;border-top:1px solid #444"><b>Use a PC for better accuracy</b> <small>(optional, being tested)</small><br>
<small>A Windows PC on your home network turns the recording into text with a bigger speech model. When the PC is off, the ear's own words print as usual. This part never uses the internet.</small>
<ul style="margin:6px 0 6px 18px;padding:0;font-size:13px"><li>Start the <a href="https://github.com/BTLtech1/esp32-label-printer-bridge/tree/main/pc-helper" target=_blank>BTL Voice Helper</a> on the PC: it shows the address to type here.</li><li>Works with the standard speech model's ears, on their newest firmware.</li><li>Turn it off while comparing two ears' own speech models.</li></ul>
PC address <input id=pc placeholder="for example 192.168.1.20" style="width:190px"> <button id=pcs type=button>Save</button> <small id=pcm></small><br><small id=pct></small></div>
<div style="margin-top:12px;padding-top:10px;border-top:1px solid #444"><b>Use an online service for better accuracy</b> <small>(optional, being tested)</small><br>
<small>No PC needed: the bridge sends the recording to a speech service on the internet and prints what comes back. It's off until you add your own key.</small>
<ul style="margin:6px 0 6px 18px;padding:0;font-size:13px"><li>While it's on, <b>your recordings go to the company you pick</b>.</li><li>If a PC is connected above, the PC is used first.</li><li>If the service can't be reached or its limit is used up, the ear's own words print.</li></ul>
<select id=osv aria-label="Online speech service" style="width:auto"><option value=0>Off</option><option value=1>Cohere Transcribe 2</option><option value=2>Groq (Whisper large)</option></select>
<span id=okw style="display:none"><input id=okk type=password autocomplete=off placeholder="paste your key" aria-label="Your key" style="width:220px"></span> <button id=oks type=button>Save</button> <button id=okf type=button style="display:none">Delete its key</button> <small id=okm></small><br>
<small id=okh></small><small id=okt style="display:block"></small></div>
<div style="margin-top:12px"><small><a href=/compare>Compare two ears</a> (two speech models side by side)</small></div>
<div id=vo style="margin-top:12px;font-size:15px"></div></div>
<script>(function(){var $=function(i){return document.getElementById(i)},last=-1,first=true,blocks={},order=null,pcv=null;
$('vp').onchange=function(){fetch('/voice-set?print='+(this.checked?1:0))};
$('vd').onchange=function(){fetch('/voice-set?digits='+(this.checked?1:0))};
$('emp').onclick=function(){fetch('/voice-set?pair=1')};
$('pcs').onclick=function(){var m=$('pcm');m.textContent='';fetch('/voice-set?pc='+encodeURIComponent($('pc').value.trim())).then(function(r){return r.ok?'saved':r.status==403?'unlock the bridge\'s page first':r.text()}).then(function(t){m.textContent=t;if(t=='saved')pcv=null}).catch(function(){m.textContent="couldn't save: is the bridge reachable?"})};
var SV=[null,['Cohere','https://dashboard.cohere.com/api-keys','https://docs.cohere.com/docs/rate-limits','1,000 labels a month'],['Groq','https://console.groq.com/keys','https://console.groq.com/docs/rate-limits','2,000 labels a day']],osd=null,okeys=[];
function oshow(){var v=+$('osv').value,h=okeys.indexOf(v)>=0,o=$('okh');$('okw').style.display=v?'':'none';$('okf').style.display=v&&h?'':'none';$('okk').placeholder=h?'(key saved)':'paste your key';o.textContent='';if(!v)return;
var a=document.createElement('a');a.href=SV[v][1];a.target='_blank';a.textContent='Get a free '+SV[v][0]+' key';var b=document.createElement('a');b.href=SV[v][2];b.target='_blank';b.textContent='check the current limit';o.append(a,', make an account, copy the key and paste it here. Free for about '+SV[v][3]+' when this was written (',b,').')}
$('osv').onchange=function(){$('okm').textContent='';$('okk').value='';oshow()};
function osend(b){$('okm').textContent='saving...';fetch('/voice-online',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b}).then(function(r){return r.ok?'saved':r.status==403?'unlock the bridge\'s page first':r.text()}).then(function(t){$('okm').textContent=t;if(t=='saved'){$('okk').value='';osd=null}}).catch(function(){$('okm').textContent="couldn't save: is the bridge reachable?"})}
$('oks').onclick=function(){osend('svc='+$('osv').value+'&key='+encodeURIComponent($('okk').value.trim()))};
$('okk').onkeydown=function(e){if(e.key=='Enter')$('oks').click()};
$('okf').onclick=function(){if(confirm('Delete this key from the bridge? Online speech turns off if it was using it.'))osend('forget='+$('osv').value)};
$('pc').onkeydown=function(e){if(e.key=='Enter')$('pcs').click()};
function kind(v){if(!v)return '';var w=v.indexOf('btws-')==0||v.indexOf('ws-')==0,b=v.indexOf('bt')==0;return 'This one is the '+(w?'Waveshare audio board':'plain-wiring')+' kind, '+(b?'BabyTalk':'standard')+' speech model.'}
var SITE='https://btltech1.github.io/btl-ear/',lat={std:'',ows:'',bt:'',ws:''};   // editions: standard; standard on the Waveshare audio board (ws-); BabyTalk (bt-); BabyTalk on the Waveshare board (btws-)
fetch(SITE+'version.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){lat.std=j.version||'';lat.ows=j.ws||''}).catch(function(){});
fetch(SITE+'babytalk/version.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){lat.bt=j.version||'';lat.ws=j.ws||''}).catch(function(){});
// where an ear's edition gets its updates: the site folder, the file, and the newest version there
function edition(v){var ws=v.indexOf('btws-')==0,bt=v.indexOf('bt-')==0,ows=v.indexOf('ws-')==0;return{url:SITE+(bt||ws?'babytalk/':''),file:ws||ows?'btl-ear-ws-app.bin':'btl-ear-app.bin',latest:ws?lat.ws:bt?lat.bt:ows?lat.ows:lat.std}}
function vdate(v){var m=/(\d{4}\.\d\d\.\d\d)/.exec(v||'');return m?m[1]:''}
// one block per paired ear, made once and then kept up to date (so typing a name isn't interrupted)
function mk(mac){var d=document.createElement('div');d.style.cssText='margin-top:10px;padding-top:10px;border-top:1px solid #444';
function el(t,p){var x=document.createElement(t);(p||d).append(x);return x}
var l1=el('div'),st=el('span',l1);l1.append(' ');var fg=el('button',l1);fg.type='button';fg.textContent='Forget';
var ss=el('small');ss.style.display='block';
var nr=el('div');nr.style.marginTop='8px';nr.append('Name this ear ');var en=el('input',nr);en.maxLength=24;en.placeholder='for example: Kitchen ear';en.style.width='200px';nr.append(' ');
var sv=el('button',nr);sv.type='button';sv.textContent='Save';nr.append(' ');var nm=el('small',nr);
var kd=el('small');kd.style.display='block';
var fr=el('div');fr.style.marginTop='8px';fr.append('Firmware: ');var ev=el('span',fr);fr.append(' ');var eu=el('button',fr);eu.type='button';eu.style.display='none';fr.append(' ');var um=el('small',fr);
var b={d:d,st:st,ss:ss,en:en,nm:nm,kd:kd,ev:ev,eu:eu,um:um,shown:null,ed:null,busy:false};
fg.onclick=function(){if(confirm('Forget this ear board? You can pair it again after. Its name is kept.'))fetch('/voice-set?forgetear='+encodeURIComponent(mac))};
sv.onclick=function(){nm.textContent='';fetch('/voice-set?ear='+encodeURIComponent(mac)+'&earname='+encodeURIComponent(en.value.trim())).then(function(r){if(!r.ok)throw 0;b.shown=null;en.blur();nm.textContent='saved'}).catch(function(){nm.textContent="couldn't save: is the bridge reachable?"})};
en.onkeydown=function(e){if(e.key=='Enter')sv.click()};en.oninput=function(){nm.textContent=''};
eu.onclick=function(){var ed=b.ed;if(!ed)return;b.busy=true;eu.disabled=true;um.textContent='Downloading...';
fetch(ed.url+'firmware/'+ed.file,{cache:'no-store'}).then(function(r){if(!r.ok)throw 'download failed';return r.blob()}).then(function(f){
var fd=new FormData();fd.append('f',f,'btl-ear-app.bin');um.textContent='Sending to the bridge...';return fetch('/ear-update?ear='+encodeURIComponent(mac),{method:'POST',body:fd})}).then(function(r){return r.text().then(function(t){if(!r.ok)throw t;b.busy=false})})
.catch(function(e){um.textContent='Update failed: '+e;eu.disabled=false;b.busy=false})};
return b}
function upd(b,e,j){var mine=j.updear==e.mac,run=j.upd>=1&&j.upd<=3;
b.st.textContent=(e.listening?'listening...':e.heard>=0&&e.heard<90?'connected':'paired')+': '+(e.name?e.name+' ('+e.mac+')':e.mac);
b.ss.textContent=e.status?'Last from it: '+e.status+'.':'';
var nmv=e.name||'';if(nmv!==b.shown&&document.activeElement!=b.en){b.shown=nmv;b.en.value=nmv}
b.kd.textContent=kind(e.ver);
if(b.busy)return;   // this browser is downloading or uploading its update
if(run&&mine){b.ev.textContent=e.ver||'?';b.eu.style.display='none';b.um.textContent=j.upd==1?'The ear is getting ready...':j.upd==2?'Sending to the ear: '+j.updpct+'%':'The ear is checking it...';return}
if(mine&&j.updmsg&&(j.upd==4||j.upd==5))b.um.textContent=(j.upd==4?'Done: ':'Update failed: ')+j.updmsg;
if(!e.ver){b.ev.textContent='unknown (press its record key to wake it; if it stays unknown, give the ear one USB install from btltech1.github.io/btl-ear to get updates here)';b.eu.style.display='none';return}
var ed=edition(e.ver);b.ed=ed;var newer=ed.latest&&vdate(e.ver)>vdate(ed.latest),old=ed.latest&&ed.latest!=e.ver&&!newer;
b.ev.textContent=e.ver+(newer?' (newer than the published one)':ed.latest&&!old?' (latest)':'');
b.eu.style.display=old&&!run?'':'none';if(old){b.eu.textContent='Update this ear to '+ed.latest;b.eu.disabled=false}}
function row(j){var d=document.createElement('div');d.style.cssText='padding:6px 0;border-top:1px solid #444';
var b=document.createElement('b');b.textContent=j.text?'"'+j.text+'"':'(nothing)';d.append(b);
var s=document.createElement('small');s.textContent=(j.by?' ('+j.by+')':'')+(j.printed?', printed.':'.')+(j.note?' '+j.note:'');d.append(s);return d}
function tick(){fetch('/voice.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){
var ears=j.ears||[],n=ears.length,max=j.earmax||1;
if(first||j.seq<last){first=false;$('vp').checked=j.print;$('vd').checked=j.digits;last=j.seq}   // first look, or the bridge restarted
$('vsz').textContent=(+j.w)+' \u00d7 '+(+j.h)+' in'+(j.flip?', turned 180\u00b0':'');
if(j.pc!==pcv&&document.activeElement!=$('pc')){pcv=j.pc;$('pc').value=j.pc||''}
$('pct').textContent=!j.pc?'Off.':j.pcup?'Connected: the PC turns recordings into text.':'No answer from '+j.pc+'. Is the BTL Voice Helper running there, and did Windows Firewall allow it on private networks?';
var ok=(j.onkeys||[]).join();if(j.online!==osd||ok!==okeys.join()){okeys=j.onkeys||[];if(j.online!==osd){osd=j.online;$('osv').value=osd}oshow()}
$('okt').textContent=j.online?j.onnote||'On.':'Off.';
var macs=ears.map(function(e){return e.mac}).join(',');
if(macs!==order){order=macs;var nb={};$('el').textContent='';ears.forEach(function(e){nb[e.mac]=blocks[e.mac]||mk(e.mac);$('el').append(nb[e.mac].d)});blocks=nb}
ears.forEach(function(e){upd(blocks[e.mac],e,j)});
$('ec').textContent=n?'('+n+' of '+max+' paired)':'(none paired yet)';
$('emp').style.display=j.pairing>0||n>=max?'none':'';$('emp').textContent=n?'Pair another ear':'Pair an ear';
$('epm').textContent=j.pairing>0?'Pairing: press the new ear board\'s record key ('+j.pairing+' s left)':n>=max?'That is as many as one bridge takes: forget one to pair another.':'';
$('es').textContent=(j.wire?'Last from the wired ear board: '+j.wire+'. ':'')+(j.printer?'':'No printer connected.');
(j.recent||[]).forEach(function(r){if(r.seq>last){last=r.seq;$('vo').prepend(row(r))}});
}).catch(function(){}).then(function(){setTimeout(tick,1000)})}tick()})()</script>
)HTML";

// Compare page: what two ears heard, side by side, to compare two speech models (for example the standard ear and
// the BabyTalk ear). The two ears are both paired with this bridge, or one is here and the other on a second
// bridge. The rows and marks are kept in this browser only.
const char COMPARE_PAGE[] PROGMEM = R"HTML(<div class=card><b>Compare two ears</b><br>
<small>Pair both ears with this bridge (its first two are compared), or pair one here and the other with a second bridge and type that bridge's address below. Put the two mics side by side, hold <b>both</b> record keys and say it once. Each result lands in its own column. (To save labels, untick "Print what it hears" on the voice page.)</small>
<div style="margin-top:12px">Other bridge <small>(leave empty to compare two ears on this one)</small>: <input id=ob placeholder="btl-printer-xxxx.local" style="width:230px"> <button id=obs type=button>Save</button></div>
<div style="margin-top:12px">What you'll say <small>(optional: rows are marked right or wrong for you)</small><br><input id=ex style="width:300px" placeholder="for example: Vietnam"></div>
<div id=sc style="margin-top:12px;font-size:15px"></div>
<table style="width:100%;margin-top:10px;border-collapse:collapse;font-size:15px"><thead><tr><th style="text-align:left;width:22%">Said</th><th id=ha style="text-align:left">First ear</th><th id=hb style="text-align:left">Second ear</th></tr></thead><tbody id=tb></tbody></table>
<small>Click a result to mark it right (&#10003;), wrong (&#10007;) or unmarked.</small>
<div style="margin-top:12px"><button id=dl type=button>Download as CSV</button> <button id=cl type=button>Clear</button></div></div>
<script>(function(){var $=function(i){return document.getElementById(i)},K='btlCompare',rows=[],seen=[-1,-1],info=[{},{}],two=false;   // two: both ears are on this bridge
try{rows=JSON.parse(localStorage.getItem(K)||'[]')}catch(e){}
try{$('ob').value=localStorage.getItem(K+'Other')||''}catch(e){}
function save(){try{localStorage.setItem(K,JSON.stringify(rows))}catch(e){}}
function other(){var a=$('ob').value.trim().replace(/^https?:\/\//,'').replace(/\/.*$/,'');return a}
$('obs').onclick=function(){try{localStorage.setItem(K+'Other',other())}catch(e){};seen[1]=-1};
function norm(t){return String(t||'').toLowerCase().replace(/[^a-z0-9 ]/g,' ').replace(/\s+/g,' ').trim()}
function model(j){var v=j.earver||'';return !v?'':v.indexOf('btws-')==0?'BabyTalk (Waveshare)':v.indexOf('bt-')==0?'BabyTalk':v.indexOf('ws-')==0?'O\u00eddo (Waveshare)':'O\u00eddo'}
function add(k,j){var t=Date.now(),txt=j.text||'',r=null;
for(var i=rows.length-1;i>=0&&t-rows[i].t<20000;i--)if(rows[i].v[k]==null&&rows[i].v[1-k]!=null){r=rows[i];break}
if(!r){r={t:t,ex:$('ex').value.trim(),v:[null,null],m:[null,null]};rows.push(r)}
r.v[k]=txt;if(r.ex)r.m[k]=norm(txt)==norm(r.ex);save();draw()}
function cell(r,k){var d=document.createElement('td');d.style.cssText='padding:6px 4px;border-top:1px solid #444;cursor:pointer';
if(r.v[k]==null){d.textContent='-';d.style.color='#888';return d}
var m=r.m[k];d.textContent=(m===true?'\u2713 ':m===false?'\u2717 ':'')+(r.v[k]?'"'+r.v[k]+'"':'(nothing)');
d.style.color=m===true?'#4c9':m===false?'#e66':'';
d.onclick=function(){r.m[k]=r.m[k]===null?true:r.m[k]===true?false:null;save();draw()};return d}
function draw(){var tb=$('tb');tb.textContent='';
for(var i=rows.length-1;i>=0;i--){var r=rows[i],tr=document.createElement('tr'),a=document.createElement('td');
a.style.cssText='padding:6px 4px;border-top:1px solid #444;color:#aaa';a.textContent=r.ex||'';tr.append(a,cell(r,0),cell(r,1));tb.append(tr)}
var s=[0,0],n=[0,0],agree=0,both=0;rows.forEach(function(r){for(var k=0;k<2;k++)if(r.m[k]!==null){n[k]++;if(r.m[k])s[k]++}
if(r.v[0]!=null&&r.v[1]!=null){both++;if(norm(r.v[0])==norm(r.v[1]))agree++}});
function f(k){return n[k]?s[k]+' of '+n[k]+' right ('+Math.round(100*s[k]/n[k])+'%)':'nothing marked yet'}
$('sc').textContent=rows.length?(name(0)+': '+f(0)+'  \u00b7  '+name(1)+': '+f(1)+'  \u00b7  same answer '+agree+' of '+both):''}
function name(k){var m=model(info[k]);return info[k].label?info[k].label+(m?' ('+m+')':''):m||(k?'Other bridge':'This bridge')}
// one of this bridge's ears, in the shape a whole bridge's voice.json has
function one(j,e,k){return{name:j.name,label:e.name||'Ear '+(k+1),earname:'',earver:e.ver,earmac:e.mac,listening:e.listening,heard:e.heard}}
function head(k,j,err){var h=$(k?'hb':'ha');h.textContent='';var b=document.createElement('div');b.textContent=err?(k?'Other bridge':'This bridge'):name(k);h.append(b);
var s=document.createElement('small');s.style.fontWeight='400';
s.textContent=err||((j.name||'')+(j.earname?' \u00b7 '+j.earname:'')+(j.label&&j.earmac?' \u00b7 '+j.earmac:'')+(j.earver?' \u00b7 '+j.earver:'')+' \u00b7 '+(!j.earmac?'no ear paired':j.listening?'listening...':j.heard>=0&&j.heard<90?'ear connected':'ear paired'));h.append(s)}
function poll(k){var u=k?other():'';if(k&&!u){if(!two)head(1,null,'type its address above, or pair a second ear with this bridge');return Promise.resolve()}
return fetch((k?'http://'+u:'')+'/voice.json',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){
if(!k){var was=two;two=!other()&&j.ears&&j.ears.length>=2;if(was!=two)seen[0]=-1}
if(!k&&two){for(var i=0;i<2;i++){info[i]=one(j,j.ears[i],i);head(i,info[i])}
if(seen[0]<0||j.seq<seen[0]){seen[0]=j.seq;draw();return}
(j.recent||[]).forEach(function(r){if(r.seq>seen[0]){seen[0]=r.seq;var w=r.from==j.ears[0].mac?0:r.from==j.ears[1].mac?1:-1;if(w>=0)add(w,r)}});return}
info[k]=j;head(k,j);if(seen[k]<0||j.seq<seen[k]){seen[k]=j.seq;draw();return}   // first look, or the bridge restarted
if(j.seq!=seen[k]){seen[k]=j.seq;add(k,j)}}).catch(function(){head(k,null,k?"can't reach it (is it on and on firmware 1.26.3 or newer?)":"can't reach this bridge")})}
$('cl').onclick=function(){if(confirm('Clear all rows?')){rows=[];save();draw()}};
$('dl').onclick=function(){function q(v){return '"'+String(v==null?'':v).replace(/"/g,'""')+'"'}
var c=[['time','said',name(0),name(0)+' right',name(1),name(1)+' right'].map(q).join(',')];
rows.forEach(function(r){c.push([new Date(r.t).toLocaleString(),r.ex,r.v[0],r.m[0]==null?'':r.m[0]?'yes':'no',r.v[1],r.m[1]==null?'':r.m[1]?'yes':'no'].map(q).join(','))});
var a=document.createElement('a');a.href=URL.createObjectURL(new Blob([c.join('\r\n')],{type:'text/csv'}));a.download='ear-compare.csv';document.body.append(a);a.click();a.remove()};
draw();(function tick(){Promise.all([poll(0),poll(1)]).then(function(){setTimeout(tick,700)})})()})()</script>
)HTML";

void setup() {
  Serial.begin(115200);
  improv.begin("BTL Print Bridge", FIRMWARE_VERSION, "ESP32-S3", "BTL Print Bridge", improvConnect);
  delay(300);
  xferDone = xSemaphoreCreateBinary();
  usbLock = xSemaphoreCreateMutex();
  loadSettings();
  fsReady = FFat.begin(true);  // formats the storage area the first time
  loadPrevLog();
  logNote((String("Started, version " FIRMWARE_VERSION ". Last restart: ") + restartReason()).c_str());
  restoreAfterRestart();
  { esp_reset_reason_t r = esp_reset_reason();
    if ((r == ESP_RST_TASK_WDT || r == ESP_RST_INT_WDT || r == ESP_RST_WDT || r == ESP_RST_PANIC) && stageMagic == 0xB71F00D5) {
      stage[sizeof stage - 1] = 0;
      logNote((String("Before that restart it was: ") + stage).c_str());
    }
    esp_task_wdt_config_t wd = {.timeout_ms = FREEZE_SECONDS * 1000, .idle_core_mask = 0, .trigger_panic = true};
    if (esp_task_wdt_reconfigure(&wd) != ESP_OK) esp_task_wdt_init(&wd);
    esp_task_wdt_add(NULL);              // watch this (the main loop's) task
    backupDogStart();                    // and the backup guard for a full lock-up
    at("starting up");
  }
  WiFi.onEvent([](WiFiEvent_t e, WiFiEventInfo_t info) {
    static bool up = false;
    if (e == ARDUINO_EVENT_WIFI_STA_GOT_IP) { if (!up) logNote("Wi-Fi: online"); up = true; }
    else if (e == ARDUINO_EVENT_WIFI_STA_DISCONNECTED && up) {
      up = false; char b[48]; snprintf(b, sizeof b, "Wi-Fi: dropped (reason %d)", (int)info.wifi_sta_disconnected.reason); logNote(b);
    }
  });
  { Preferences p; p.begin("btl", true); for (int n = 1; n <= FLIER_COUNT; n++) { flierName[n] = p.getString(("f" + String(n)).c_str(), ""); flierBatch[n] = p.getInt(("b" + String(n)).c_str(), 10);
      int a = p.getInt(("a" + String(n)).c_str(), n); btnAct[n] = validAct(a) ? a : n;
      btnUrl[n] = p.getString(("u" + String(n)).c_str(), ""); loadBtnCfg(p, n); }
    cfgTz = p.getString("tz", cfgTz); cfgDblReprint = p.getBool("dbl", true); cfgBootRows = p.getBool("bootrows", true);
    pwSalt = p.getString("pws", ""); pwHash = p.getString("pwh", ""); pwToken = p.getString("pwt", ""); p.end(); }
  startButtons();   // BOOT and the wired buttons, read by interrupt
  { uint64_t mac = ESP.getEfuseMac(); char sfx[8]; snprintf(sfx, sizeof sfx, "-%02x%02x", (uint8_t)(mac >> 32), (uint8_t)(mac >> 40)); hostName = String(BRIDGE_NAME) + sfx; }
  factoryName = hostName;
  { Preferences p; p.begin("bridge", true); String h = p.getString("host", ""); p.end(); if (validHost(h)) hostName = h; }   // took over a replaced board's name
  xTaskCreatePinnedToCore(usbHostTask, "usbhost", 4096, nullptr, 5, nullptr, 0);
  xTaskCreatePinnedToCore(usbClientTask, "usbclient", 6144, nullptr, 5, nullptr, 0);
  startWifi();
  booting = false;
  startEarLink();   // voice labels; also in setup mode: away from home the bridge's hotspot carries the ear's labels
  web.on("/", handleRoot);
  web.on("/status", handleStatus);
  web.on("/log", handleLog);
  web.on("/log-file", handleLogFile);
  web.on("/pins", handlePins);
  web.on("/fliers.json", handleFliersJson);
  web.on("/flier-file", handleFlierFile);
  web.on("/flier-put", HTTP_POST, [] { if (!pwBlocked()) handleFlierPutDone(); }, [] { if (pwAuthed()) handleFlierPutUpload(); });
  web.on("/boards", handleBoards);
  web.on("/takeover", HTTP_POST, [] { if (!pwBlocked()) handleTakeover(); });
  web.on("/settings.json", [] { if (!pwBlocked()) handleSettingsJson(); });
  web.on("/settings-put", HTTP_POST, [] { if (!pwBlocked()) handleSettingsPut(); });
  web.on("/handover", HTTP_POST, [] { if (!pwBlocked()) handleHandover(); });
  web.on("/lastlabel.png", []() {
    if (pwBlocked()) return;   // may be a shipping label: only for unlocked browsers when a page password is set
    if (!lastPng) { web.send(404, "text/plain", "No label picture received since the bridge started."); return; }
    web.send_P(200, "image/png", (const char *)lastPng, lastPngLen);
  });
  web.on("/windows.ps1", handleWinScript);
  web.on("/save", HTTP_POST, [] { if (!pwBlocked()) handleSave(); });
  web.on("/unlock", HTTP_POST, handleUnlock);
  web.on("/lock", handleLockBrowser);
  web.on("/test", HTTP_POST, handleTest);
  web.on("/test-tspl", HTTP_POST, handleTestTspl);
  web.on("/set-lang", [] { if (!pwBlocked()) handleSetLang(); });
  web.on("/voice", []() { String h = FPSTR(PAGE_HEAD); h.replace("<title>BTL Print Bridge</title>", "<title>Voice labels (" + hostName + ")</title>"); h += "<p><a href=/>&larr; Back to the bridge</a></p>"; h += FPSTR(VOICE_PAGE); web.send(200, "text/html", h); });
  web.on("/voice.json", handleVoiceJson);
  web.on("/say", HTTP_GET, handleSayPage);
  web.on("/say", HTTP_POST, handleSay);   // printing stays open, like the other print buttons
  web.on("/label-icon.png", [] { web.sendHeader("Cache-Control", "max-age=604800"); web.send_P(200, "image/png", (const char *)LABEL_ICON, sizeof LABEL_ICON); });
  web.on("/compare", []() { String h = FPSTR(PAGE_HEAD); h.replace("<title>BTL Print Bridge</title>", "<title>Compare ears (" + hostName + ")</title>"); h += "<p><a href=/voice>&larr; Voice labels</a></p>"; h += FPSTR(COMPARE_PAGE); web.send(200, "text/html", h); });
  web.on("/voice-set", [] { if (!pwBlocked()) handleVoiceSet(); });
  web.on("/voice-online", HTTP_POST, [] {   // POST, so a key never ends up in an address
    if (pwBlocked()) return;
    if (web.hasArg("forget")) { onlineForget(web.arg("forget").toInt()); web.send(200, "text/plain", "ok"); return; }
    const char *e = onlineSet(web.arg("svc").toInt(), web.arg("key"));
    web.send(e ? 400 : 200, "text/plain", e ? e : "ok");
  });
  web.on("/ear-update", HTTP_POST, [] { if (!pwBlocked()) handleEarUpdDone(); }, [] { if (pwAuthed()) handleEarUpdUpload(); });
  web.on("/share-done", handleShareDone);
  web.on("/flier", HTTP_POST, [] { if (web.arg("do") == "print" || !pwBlocked()) handleFlier(); });   // printing a flier never needs the password
  web.on("/buttons", HTTP_POST, [] { if (!pwBlocked()) handleButtons(); });
  web.on("/press", HTTP_POST, handlePress);
  web.on("/raw", HTTP_POST, handleRawDone, handleRawUpload);
  web.on("/label", HTTP_POST, handleLabelDone, handleLabelUpload);
  web.on("/update", HTTP_POST, [] { if (!pwBlocked()) handleUpdateDone(); }, [] { if (pwAuthed()) handleUpdateUpload(); });
  web.on("/favicon.ico", [] { web.send(204); });   // the page links its own icon; don't answer this with the home page
  web.onNotFound([] { web.sendHeader("Location", "/"); web.send(302); });
  { const char *hk[] = {"Origin", "Cookie"}; web.collectHeaders(hk, 2); }   // for allowHomeOrigin() and the page password
  web.begin();
}

void loop() {
  at("idle");
  improv.handle();
  if (restartSoon && millis() > restartAt) { serviceLogFile(true); ESP.restart(); }
  if (setupMode) { dns.processNextRequest(); serviceSetupRetry(); }
  at("reading the ear board"); serviceEar();
  at("answering the page"); web.handleClient();
  if (langCheckPending) { langCheckPending = false; applyPrinterLang(); }
  updateLed();
  if (!setupMode) {
    at("taking a print from the computer"); serviceRawPrinting();
    at("reading the buttons"); serviceButtons();
    at("printing a saved flier"); serviceFlierJob();
    at("reprinting"); serviceReprint(); at("link button"); serviceLink();
    { static bool clockSet = false; if (!clockSet && WiFi.status() == WL_CONNECTED) { clockSet = true; startClockIfNeeded(); } }
    at("checking the order queue"); pollQueue();
    at("checking it's online"); serviceHealth();
    at("looking for the home Wi-Fi"); serviceTravelWifi();
    at("idle");
    if (WiFi.status() != WL_CONNECTED) { static uint32_t lastTry = 0; if (millis() - lastTry > 30000) { lastTry = millis(); WiFi.reconnect(); } }
  }
  at("saving the log"); serviceLogFile();
  at("idle");
  delay(1);
}
