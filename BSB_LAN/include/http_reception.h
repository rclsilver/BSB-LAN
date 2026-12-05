/* Non-blocking HTTP reception, and the requests served while BSB-LAN waits
 * for the heating bus.
 *
 * httpReception() accepts connections into a fixed number of slots and reads
 * their request lines without waiting (src/HttpQueue/HttpQueue.h). It answers
 * the whitelist (/JL, /JV, and /dumpstate during /QD) at once, and queues all
 * other requests; loop() takes them one by one, in arrival order, and handles
 * them as before. busWaitService() is the bus driver's wait hook: it runs
 * httpReception() during long bus waits, so the whitelist keeps answering
 * while loop() is busy. It also runs mqtt_service_in_wait() (mqtt_handler.h).
 *
 * A whitelist route may thus run in the middle of any other route, inside a
 * bus wait. serveWhitelistSlot() saves and restores what the routes share
 * (client, output buffers, decodedTelegram). Whitelist routes must not call
 * strtok(), access the bus, nor change the configuration, the bus destination
 * or the EEPROM.
 */

#include "../src/HttpQueue/HttpQueue.h"

// Progress of a running /QD dump, answered on GET /dumpstate.
struct DumpStatusInfo {
  bool active;      // a /QD dump is running
  DumpState state;
  uint8_t device;
  uint16_t current;
  uint16_t total;
  uint32_t served;  // number of /dumpstate requests answered so far
};
DumpStatusInfo dumpStatus = {false, DUMP_RUNNING, 0, 0, 0, 0};

HttpQueue<ComClient, BSB_HTTP_SLOTS, BSB_HTTP_LINE_CAP> httpQueue;

// The trusted IP address check of loop(), also applied when accepting.
bool isTrustedClient(IPAddress ip) {
  // Use the overriden operater for a safe comparison, note, that != is not overriden.
  return !((trusted_ip_addr[0] != 0 && ! (ip == trusted_ip_addr))
       && (trusted_ip_addr2[0] != 0 && ! (ip == trusted_ip_addr2)));
}

// "401 Authorization Required"; the caller flushes and closes the connection.
void printAuthRequired() {
  printHTTPheader(HTTP_AUTH_REQUIRED, MIME_TYPE_TEXT_HTML, HTTP_ADD_CHARSET_TO_HEADER, HTTP_FILE_NOT_GZIPPED, HTTP_NO_DOWNLOAD, HTTP_DO_NOT_CACHE);
  printPStr(auth_req_html, sizeof(auth_req_html));
}

// Body of /JL, after the opening "{\r\n".
void printJsonConfigBody() {
  // listEnumValues() reads decodedTelegram (type, isswitch, enable_byte,
  // payload) to decide how to list enum values: without a reset, the possible
  // values of the configuration options would depend on the last telegram
  // decoded, e.g. a "disabled" entry left over from a parameter read before.
  resetDecodedTelegram();
  generateJSONwithConfig();
  printToWebClient("\r\n}\r\n");
}

// Body of /JV, after the opening "{\r\n".
void printJsonVersionBody() {
  printFmtToWebClient("\"api_version\": \"" JSON_MAJOR "." JSON_MINOR "\"\r\n}");
}

// Complete /dumpstate response, written straight to c. Served by the reception
// while a /QD runs, and by loop() for a /dumpstate that was read before its
// /QD started and therefore waited in queue behind it: it then gets the final
// state of that dump.
void printDumpStatus(ComClient& c) {
  c.println("HTTP/1.1 200 OK");
  c.println("Content-Type: application/json");
  c.println("Cache-Control: no-store");
  c.println("Connection: close");
  c.println();

  c.print("{\"state\":\"");

  switch (dumpStatus.state) {
    case DUMP_SUCCESS:
      c.print("success");
      break;

    case DUMP_FAILED:
      c.print("failed");
      break;

    default:
      c.print("running");
      break;
  }

  c.print("\",\"device\":");
  c.print(dumpStatus.device);
  c.print(",\"current\":");
  c.print(dumpStatus.current);
  c.print(",\"total\":");
  c.print(dumpStatus.total);
  c.print("}");
}

// Publishes the /QD progress for /dumpstate, and services the wait hook if it
// is due. Returns true once a /dumpstate request has been answered with these
// values, also when it was answered during a bus wait since the previous call.
bool handleDumpStatusClient(DumpState state, uint8_t device, uint16_t current, uint16_t total) {
  static uint32_t servedBefore = 0;  // dumpStatus.served when these values were published
  if (!dumpStatus.active || state != dumpStatus.state || device != dumpStatus.device || current != dumpStatus.current || total != dumpStatus.total) {
    servedBefore = dumpStatus.served;
  }
  dumpStatus.active = true;
  dumpStatus.state = state;
  dumpStatus.device = device;
  dumpStatus.current = current;
  dumpStatus.total = total;
  bus->serviceWait(0);
  return dumpStatus.served != servedBefore;
}

// What a whitelist route may change, saved while it runs. Static: it is too
// big for the stack of whatever the route interrupts.
static struct {
  PrefixedClient<ComClient, BSB_HTTP_LINE_CAP> client;
  int bigBuffPos;
  char bigBuff[OUTBUF_USEFUL_LEN + OUTBUF_LEN];
  char outBuf[OUTBUF_LEN];
  decodedTelegram_t decodedTelegram;
} whitelistSaved;

// Answers a ready whitelist slot and closes it, leaving client, the output
// buffers and decodedTelegram as they were.
static void serveWhitelistSlot(int8_t slot) {
  whitelistSaved.client = client;
  whitelistSaved.bigBuffPos = bigBuffPos;
  memcpy(whitelistSaved.bigBuff, bigBuff, bigBuffPos);
  memcpy(whitelistSaved.outBuf, outBuf, sizeof(outBuf));
  whitelistSaved.decodedTelegram = decodedTelegram;
  decodedTelegram.telegramDump = nullptr;  // owned by the saved telegram
  client = httpQueue.clientOf(slot);
  bigBuffPos = 0;

  HttpRoute route = httpQueue.routeOf(slot);
  if (!httpQueue.authorized(slot)) {
    printAuthRequired();
  } else if (route == HttpRoute::DumpStatus) {
    printDumpStatus(httpQueue.clientOf(slot));
    dumpStatus.served++;
  } else {
    // Same bytes as the /J handler in loop() writes for these routes.
    printHTTPheader(HTTP_OK, MIME_TYPE_APP_JSON, HTTP_ADD_CHARSET_TO_HEADER, HTTP_FILE_NOT_GZIPPED, HTTP_NO_DOWNLOAD, HTTP_DO_NOT_CACHE);
    printToWebClient("\r\n");
    printToWebClient("{\r\n");
    if (route == HttpRoute::JsonConfig) {
      printJsonConfigBody();
    } else {
      printJsonVersionBody();
    }
  }
  forcedflushToWebClient();
  httpQueue.releaseServed(slot);

  if (decodedTelegram.telegramDump) free(decodedTelegram.telegramDump);
  decodedTelegram = whitelistSaved.decodedTelegram;
  memcpy(outBuf, whitelistSaved.outBuf, sizeof(outBuf));
  memcpy(bigBuff, whitelistSaved.bigBuff, whitelistSaved.bigBuffPos);
  bigBuffPos = whitelistSaved.bigBuffPos;
  client = whitelistSaved.client;
  whitelistSaved.client = ComClient();  // do not keep a reference to the connection
}

// Accepts new connections while slots are free, reads what they sent, and
// answers at most one whitelist request. Never waits for a client.
void httpReception() {
  if (server == nullptr) return;
  while (httpQueue.canAdmit()) {
    ComClient c = server->accept();
    if (!c) break;
    IPAddress remoteIP = c.remoteIP();
    if (!isTrustedClient(remoteIP)) {
      // reject clients from unauthorized IP addresses;
      printFmtToDebug("Rejected access from %d.%d.%d.%d (Trusted 1: %d.%d.%d.%d, Trusted 2: %d.%d.%d.%d.\r\n",
        remoteIP[0], remoteIP[1], remoteIP[2], remoteIP[3],
        trusted_ip_addr[0], trusted_ip_addr[1], trusted_ip_addr[2], trusted_ip_addr[3],
        trusted_ip_addr2[0], trusted_ip_addr2[1], trusted_ip_addr2[2], trusted_ip_addr2[3]);
      c.stop();
      continue;
    }
    httpQueue.admit(c, millis());
  }

  static char base64_user_pass[88];  // same encoding as the header check in loop()
  Base64.encode(base64_user_pass, USER_PASS, strlen(USER_PASS));
  HttpQueueConfig queueConfig = {5000, BSB_HTTP_QUEUE_MAX_AGE, PASSKEY, USER_PASS[0] ? base64_user_pass : nullptr};  // 5000: httpRequestTimeout in loop()
  httpQueue.configure(queueConfig);
  httpQueue.poll(millis(), dumpStatus.active);

  int8_t slot = httpQueue.nextToServe();
  if (slot >= 0) {
    serveWhitelistSlot(slot);
  }
}

// Registered with bus->setWaitHook(): runs during long bus waits, at most
// every BUS_WAIT_HOOK_INTERVAL_MS.
void busWaitService() {
  static bool running = false;
  if (running) return;
  running = true;
#if defined(ESP32)
  esp_task_wdt_reset();
#endif
  httpReception();
  mqtt_service_in_wait();
  running = false;
}
