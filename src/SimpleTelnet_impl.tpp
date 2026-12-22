/*
 * SimpleTelnet_impl.tpp — template method implementations
 *
 * This file is included at the bottom of SimpleTelnet.h.
 * Do NOT include it directly.
 *
 * Covers TASK-258 (connection management), TASK-259 (Stream interface),
 * TASK-260 (CLI input mode), and TASK-261 (printf helpers).
 *
 * Design constraints (all methods):
 *   - No String objects anywhere
 *   - No dynamic allocation in normal operation (only in printf overflow path)
 *   - No project-specific headers — Arduino.h + platform WiFi header only
 *   - ESP8266 and ESP32 differences isolated behind #ifdef guards
 */

// -------------------------------------------------------------------------
// Constructor
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
SimpleTelnet<MAX_CLIENTS>::SimpleTelnet(uint16_t port)
  : _server(port)
  , _connectedCount(0)
  , _port(port)
  , _keepAliveInterval(SIMPLETELNET_KEEPALIVE_MS)
  , _lastKeepAliveCheck(0)
  , _lineMode(false)
  , _newlineChar('\n')
  , _lastWasCR(false)
  , _inputLen(0)
  , _onConnect(nullptr)
  , _onDisconnect(nullptr)
  , _onReconnect(nullptr)
  , _onConnectionAttempt(nullptr)
  , _onInput(nullptr)
{
  memset(_clientActive, false, sizeof(_clientActive));
  memset(_ip, 0, sizeof(_ip));
  memset(_attemptIp, 0, sizeof(_attemptIp));
  memset(_writeErrors, 0, sizeof(_writeErrors));
  memset(_txDropped, 0, sizeof(_txDropped));
  memset(_dropToEol, 0, sizeof(_dropToEol));
  memset(_midLine, 0, sizeof(_midLine));
  memset(_stalled, 0, sizeof(_stalled));
  memset(_stalledSince, 0, sizeof(_stalledSince));
  _txLine[0] = '\r';
  _txLine[1] = '\n';
  _txLineLen = 0;
  _txLineLastMs = 0;
  _txFed = false;
  memset(_inputBuf, 0, sizeof(_inputBuf));
}

// -------------------------------------------------------------------------
// Lifecycle
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::begin(bool checkWiFi) {
  if (checkWiFi) {
#if defined(ARDUINO_ARCH_ESP8266)
    // isSet() exists on ESP8266 IPAddress
    if (WiFi.status() != WL_CONNECTED && !WiFi.softAPIP().isSet()) return false;
#elif defined(ARDUINO_ARCH_ESP32)
    // ESP32 IPAddress has no isSet(); compare string instead
    if (WiFi.status() != WL_CONNECTED &&
        WiFi.softAPIP().toString() == "0.0.0.0") return false;
#endif
  }
  _server.begin();
  _server.setNoDelay(true);
  _lastKeepAliveCheck = millis();  // anchor keep-alive timer to now
  return true;
}

template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::begin(uint16_t port, bool checkWiFi) {
  _port = port;
  _server = WiFiServer(port);
  return begin(checkWiFi);
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::stop() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i]) _disconnectClient(i, true);
  }
  _server.stop();
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::loop() {
  _acceptNewClients();
  _checkKeepAlive();
  if (_txFed && (uint32_t)(millis() - _txLineLastMs) >= SIMPLETELNET_LINE_IDLE_MS) {
    // Data without a line end, such as a prompt or a bootloader reply: do not hold it back.
    // Whatever comes next is new, so a client that lost a piece gets it again from here.
    _txFed = false;
    _sendCollected(true);
    memset(_dropToEol, 0, sizeof(_dropToEol));
  }
  if (_onInput) _processInput();
}

// -------------------------------------------------------------------------
// Mode selection
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::setLineMode(bool enable) {
  _lineMode = enable;
}

template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::isLineMode() const {
  return _lineMode;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::setNewlineChar(char c) {
  _newlineChar = c;
}

// -------------------------------------------------------------------------
// Connection state
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
uint8_t SimpleTelnet<MAX_CLIENTS>::connectedCount() const {
  return _connectedCount;
}

template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::isConnected() const {
  return _connectedCount > 0;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::disconnectClient() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i]) _disconnectClient(i, true);
  }
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::disconnectClient(uint8_t index, bool triggerEvent) {
  if (index < MAX_CLIENTS && _clientActive[index]) {
    _disconnectClient(index, triggerEvent);
  }
}

// -------------------------------------------------------------------------
// IP helpers
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
const char* SimpleTelnet<MAX_CLIENTS>::clientIP(uint8_t idx) const {
  if (idx < MAX_CLIENTS) return _ip[idx];
  return _ip[0];
}

template<uint8_t MAX_CLIENTS>
const char* SimpleTelnet<MAX_CLIENTS>::getIP() const {
  // ESPTelnet compatibility alias: return IP of first active slot, or slot 0
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i]) return _ip[i];
  }
  return _ip[0];
}

template<uint8_t MAX_CLIENTS>
const char* SimpleTelnet<MAX_CLIENTS>::getLastAttemptIP() const {
  return _attemptIp;
}

// -------------------------------------------------------------------------
// Keep-alive
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::setKeepAliveInterval(uint16_t ms) {
  _keepAliveInterval = ms;
}

template<uint8_t MAX_CLIENTS>
uint16_t SimpleTelnet<MAX_CLIENTS>::getKeepAliveInterval() const {
  return _keepAliveInterval;
}

// -------------------------------------------------------------------------
// Callbacks
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::onConnect(SimpleTelnetCallback f) {
  _onConnect = f;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::onDisconnect(SimpleTelnetCallback f) {
  _onDisconnect = f;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::onReconnect(SimpleTelnetCallback f) {
  _onReconnect = f;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::onConnectionAttempt(SimpleTelnetCallback f) {
  _onConnectionAttempt = f;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::onInputReceived(SimpleTelnetCallback f) {
  _onInput = f;
}

// -------------------------------------------------------------------------
// Stream — write (broadcast to all active clients)
// -------------------------------------------------------------------------
// A short write is the normal result on ESP8266 once the lwIP send buffer fills.
// It used to be treated as success while the unwritten tail was discarded and the
// caller was told the full count went out, which is how a busy console silently
// truncates. Report the count the TCP stack actually took, and count the rest.
//
// There is deliberately no retry. ClientContext::_write_from_source already blocks
// while the peer keeps making progress and only returns short after _timeout_ms
// with none, and this class sets that to _keepAliveInterval (1000 ms by default,
// see _connectClient). A retry after that point either waits another full timeout
// on a socket that has just proven it is not draining, or, bounded any tighter,
// never gets to run. An earlier version shipped exactly such a bounded retry and
// it was inert for that reason.
template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::_writeToClient(uint8_t idx, const uint8_t* buf, size_t size) {
  const size_t sent = _clients[idx].write(buf, size);
  if (sent == 0) {
    // Not one byte accepted within the whole timeout: the reliable dead-connection
    // signal the error counter exists for.
    _onWriteError(idx);
  } else {
    _writeErrors[idx] = 0;
  }
  if (sent < size) _txDropped[idx] += (uint32_t)(size - sent);
  return sent;
}

template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::write(uint8_t val) {
  return write(&val, 1);
}

template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::write(const uint8_t* buf, size_t size) {
  if (_connectedCount == 0 || buf == nullptr || size == 0) return 0;
  _sendCollected();                    // keep the order with writeWholeLines()

  // Broadcast: report the most any single client accepted. Returning the minimum
  // would let one stalled client mask delivery to the others, and the Stream
  // contract describes the stream, not the slowest subscriber.
  size_t best = 0;
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) continue;
    const size_t sent = _writeToClient(i, buf, size);
    if (sent > best) best = sent;
  }
  return best;
}

// -------------------------------------------------------------------------
// writeWholeLines — line-atomic broadcast (GH #715, see the header)
// -------------------------------------------------------------------------
// Why collect instead of passing pieces on: a serial line arrives a few bytes at
// a time. With TCP_NODELAY every piece becomes its own segment, and lwIP refuses
// a write once its short segment queue is full, however much buffer space
// availableForWrite() still reports. A line must therefore go out as one write.
template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::writeWholeLines(const uint8_t* buf, size_t size) {
  if (buf == nullptr || size == 0) return 0;
  if (_connectedCount == 0) { _txLineLen = 0; return 0; }

  for (size_t k = 0; k < size; k++) {
    _txLine[2 + _txLineLen++] = buf[k];
    if (buf[k] == '\n' || _txLineLen == SIMPLETELNET_TX_LINE_LEN) _sendCollected();
  }
  _txLineLastMs = millis();
  _txFed = true;
  return size;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_sendCollected(bool idle) {
  const size_t n = _txLineLen;
  if (n == 0) return;
  _txLineLen = 0;                      // first: a callback below may write again
  const bool endsLine = (_txLine[2 + n - 1] == '\n');

  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) continue;

    if (_dropToEol[i]) {
      // This client lost an earlier part of this line.
      _txDropped[i] += (uint32_t)n;
      if (endsLine) _dropToEol[i] = false;
      continue;
    }

    // _midLine after a dropped line end means the client still holds a cut line:
    // _stalled marks that case, and the CR LF in front closes it.
    const bool closeCut = _midLine[i] && _stalled[i] && !idle;
    const uint8_t* p = closeCut ? _txLine : _txLine + 2;
    const size_t want = closeCut ? n + 2 : n;

    size_t sent = 0;
#if defined(ARDUINO_ARCH_ESP8266)
    if ((size_t)_clients[i].availableForWrite() >= want) {
      _clients[i].setTimeout(SIMPLETELNET_LINE_WAIT_MS);
      sent = _clients[i].write(p, want);
      _clients[i].setTimeout(_keepAliveInterval);
    }
#else
    // availableForWrite() is not implemented for the ESP32 WiFiClient.
    sent = _clients[i].write(p, want);
#endif

    if (sent == want) {
      _midLine[i] = !endsLine && !idle;
      _stalled[i] = false;
      _writeErrors[i] = 0;
      continue;
    }

    // Refused, or cut by the TCP stack: skip the rest of this line.
    _txDropped[i] += (uint32_t)(want - sent < n ? want - sent : n);   // without the CR LF
    if (sent > 0) _midLine[i] = true;
    _dropToEol[i] = !endsLine;
    const uint32_t now = millis();
    if (!_stalled[i] || sent > 0) {
      _stalled[i] = true;
      _stalledSince[i] = now;
    } else if ((uint32_t)(now - _stalledSince[i]) >= SIMPLETELNET_STALL_MS) {
      _disconnectClient(i, true, false); // took nothing for this long: dead or hung peer
    }
  }
}

// -------------------------------------------------------------------------
// Stream — read (from first client with available data)
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
int SimpleTelnet<MAX_CLIENTS>::available() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i]) {
      int n = _clients[i].available();
      if (n > 0) return n;   // return first non-zero, not sum
    }
  }
  return 0;
}

template<uint8_t MAX_CLIENTS>
int SimpleTelnet<MAX_CLIENTS>::read() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i] && _clients[i].available()) {
      return _clients[i].read();
    }
  }
  return -1;
}

template<uint8_t MAX_CLIENTS>
int SimpleTelnet<MAX_CLIENTS>::peek() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i] && _clients[i].available()) {
      return _clients[i].peek();
    }
  }
  return -1;
}

// -------------------------------------------------------------------------
// Stream — read from one specific slot
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
int SimpleTelnet<MAX_CLIENTS>::availableFrom(uint8_t idx) {
  if (idx >= MAX_CLIENTS || !_clientActive[idx]) return 0;
  return _clients[idx].available();
}

template<uint8_t MAX_CLIENTS>
int SimpleTelnet<MAX_CLIENTS>::readFrom(uint8_t idx) {
  if (idx >= MAX_CLIENTS || !_clientActive[idx]) return -1;
  return _clients[idx].read();
}

template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::isSlotActive(uint8_t idx) const {
  return idx < MAX_CLIENTS && _clientActive[idx];
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::flush() {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) continue;
#if defined(ARDUINO_ARCH_ESP8266)
    // flush(0): non-blocking nudge — tells the TCP stack to send any data
    // sitting in the send buffer without blocking for ACKs.
    //
    // Deliberately ignoring the return value.  ESPTelnet had a no-op flush()
    // (inherited from Stream), and callers like DebugFlush() invoke this very
    // frequently.  Treating flush timeouts as write errors caused spurious
    // disconnects because:
    //   - TCP delayed ACK (up to 200 ms) makes flush(timeout_ms) return false
    //     even when the connection is perfectly healthy.
    //   - DebugFlush() is called after every OT message and from MQTT/sensor
    //     code, so 3 timeout failures accumulate quickly and evict the client.
    //
    // Dead connections are detected reliably by _checkKeepAlive() via
    // status() == ESTABLISHED, which is the correct mechanism for this.
    _clients[i].flush(0);
#else
    _clients[i].flush();
#endif
  }
}

// -------------------------------------------------------------------------
// printf helpers (TASK-261)
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::printf(const char* fmt, ...) {
  if (!_hasActiveClient()) return 0;

  char loc_buf[SIMPLETELNET_PRINTF_STACK_LEN];
  va_list arg;
  va_start(arg, fmt);
  int len = vsnprintf(loc_buf, sizeof(loc_buf), fmt, arg);
  va_end(arg);

  if (len < 0) return 0;
  if (len < (int)sizeof(loc_buf)) {
    return write((uint8_t*)loc_buf, (size_t)len);
  }

  // Output exceeds stack buffer — fall back to heap.
  char* temp = (char*)malloc((size_t)len + 1);
  if (!temp) return 0;
  // MUST restart va_list — the first one was consumed by vsnprintf above.
  va_start(arg, fmt);
  vsnprintf(temp, (size_t)len + 1, fmt, arg);
  va_end(arg);
  size_t written = write((uint8_t*)temp, (size_t)len);
  free(temp);
  return written;
}

#if defined(ARDUINO_ARCH_ESP8266)
template<uint8_t MAX_CLIENTS>
size_t SimpleTelnet<MAX_CLIENTS>::printf_P(PGM_P fmt, ...) {
  if (!_hasActiveClient()) return 0;

  char loc_buf[SIMPLETELNET_PRINTF_STACK_LEN];
  va_list arg;
  va_start(arg, fmt);
  // vsnprintf_P reads the format string from flash (PROGMEM) on ESP8266.
  int len = vsnprintf_P(loc_buf, sizeof(loc_buf), fmt, arg);
  va_end(arg);

  if (len < 0) return 0;
  if (len < (int)sizeof(loc_buf)) {
    return write((uint8_t*)loc_buf, (size_t)len);
  }

  // Output exceeds stack buffer — fall back to heap.
  char* temp = (char*)malloc((size_t)len + 1);
  if (!temp) return 0;
  // MUST restart va_list — the first one was consumed above.
  va_start(arg, fmt);
  vsnprintf_P(temp, (size_t)len + 1, fmt, arg);
  va_end(arg);
  size_t written = write((uint8_t*)temp, (size_t)len);
  free(temp);
  return written;
}
#endif

// -------------------------------------------------------------------------
// Private helpers — connection management (TASK-258)
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_acceptNewClients() {
  if (!_server.hasClient()) return;
  // TASK-398: ESP8266 Arduino Core 3.0+ renamed available() -> accept(); the
  // old method was kept as deprecated. Pre-3.0 cores (2.7.4, 2.6.3, 2.5.2)
  // have ONLY available(). Pick the right call at compile time so this
  // library builds on both legacy (2.x) and modern (3.x) cores.
#if defined(ARDUINO_ESP8266_RELEASE_2_7_4) \
 || defined(ARDUINO_ESP8266_RELEASE_2_7_3) \
 || defined(ARDUINO_ESP8266_RELEASE_2_7_2) \
 || defined(ARDUINO_ESP8266_RELEASE_2_7_1) \
 || defined(ARDUINO_ESP8266_RELEASE_2_6_3) \
 || defined(ARDUINO_ESP8266_RELEASE_2_5_2)
  WiFiClient newClient = _server.available();
#else
  WiFiClient newClient = _server.accept();
#endif
  if (!newClient) return;

  // Find a free slot first.
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) {
      _connectClient(i, newClient);
      return;
    }
  }

  // All slots full.
  // Store the attempt IP and fire the notification callback.
  _extractIP(newClient.remoteIP(), _attemptIp, sizeof(_attemptIp));
  if (_onConnectionAttempt) _onConnectionAttempt(_attemptIp);

  // Reconnect check: same IP as a current occupant. The connecting side most
  // likely tore down an old connection and reconnected, and the old slot may
  // not have been detected as dead yet; rotate that slot rather than refusing
  // them. Applies to every slot, so a crashed client can reclaim its place
  // even when another client holds the other slot.
  //
  // Several slots can carry the same address (two tools on one host). Evict the
  // one with the most unacknowledged outbound data, i.e. the least send-buffer
  // room: a live peer ACKs within milliseconds, a hung or vanished one leaves
  // bytes queued. Taking the first match instead evicted the other, healthy
  // tool, and the two then kept evicting each other while the stale socket
  // stayed (measured on a bench gateway: over 50 s of churn). On a tie, for
  // example two live clients or no traffic yet, the first match is kept.
  int victim = -1;
  int victimRoom = 0;
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i] && strncmp(_attemptIp, _ip[i], SIMPLETELNET_IP_LEN) == 0) {
      const int room = _clients[i].availableForWrite();
      if (victim < 0 || room < victimRoom) {
        victim = i;
        victimRoom = room;
      }
    }
  }
  if (victim >= 0) {
    _disconnectClient((uint8_t)victim, false);     // evict old, no disconnect event
    _connectClient((uint8_t)victim, newClient);    // accept new
    if (_onReconnect) _onReconnect(_ip[victim]);
    return;
  }

  newClient.stop();
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_connectClient(uint8_t idx, WiFiClient& c) {
  // Copy the client handle into the slot — WiFiClient copy is valid on
  // both ESP8266 and ESP32 (ref-counted handle internally).
  _clients[idx] = c;
  _clients[idx].setNoDelay(true);
  _clients[idx].setTimeout(_keepAliveInterval);
  _extractIP(_clients[idx].remoteIP(), _ip[idx], sizeof(_ip[idx]));
  _clientActive[idx] = true;
  _writeErrors[idx] = 0;
  _dropToEol[idx] = false;
  _midLine[idx] = false;
  _stalled[idx] = false;
  _connectedCount++;
  _drainClient(idx);                           // flush telnet negotiation
  if (_onConnect) _onConnect(_ip[idx]);
#if defined(ARDUINO_ARCH_ESP8266)
  // Non-blocking flush: nudge the TCP stack to send the connect banner
  // immediately rather than waiting for the next yield().  Without this the
  // banner may sit in the send buffer for tens of milliseconds.
  _clients[idx].flush(0);
#endif
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_disconnectClient(uint8_t idx, bool triggerEvent, bool waitForAcks) {
  if (!_clientActive[idx]) return;
  if (waitForAcks) {
    _drainClient(idx);
    _clients[idx].stop();
  } else {
    // A peer that takes nothing never ACKs either: the drain (1000 ms) and the
    // default stop() (300 ms) would hold up the caller for nothing.
#if defined(ARDUINO_ARCH_ESP8266)
    _clients[idx].stop(1);
#else
    _clients[idx].stop();
#endif
  }
  if (triggerEvent && _onDisconnect) _onDisconnect(_ip[idx]);
  _ip[idx][0] = '\0';
  _clientActive[idx] = false;
  _writeErrors[idx] = 0;
  if (_connectedCount > 0) _connectedCount--;
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_checkKeepAlive() {
  uint32_t now = millis();
  if ((uint32_t)(now - _lastKeepAliveCheck) < _keepAliveInterval) return;
  _lastKeepAliveCheck = now;

  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) continue;
    bool alive;
#if defined(ARDUINO_ARCH_ESP8266)
    // client.status() == ESTABLISHED is the reliable liveness check on ESP8266.
    // client.connected() can return stale true after abrupt disconnect.
    // ESTABLISHED = 4 is the lwIP TCP_STATE enum value.
    // Reference: ESPTelnetBase.cpp isConnected().
    alive = (_clients[i].status() == 4 /* ESTABLISHED */);
#elif defined(ARDUINO_ARCH_ESP32)
    alive = _clients[i].connected();
#endif
    if (!alive) _disconnectClient(i, true);
  }
}

// -------------------------------------------------------------------------
// Private helpers — input processing (TASK-260)
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_processInput() {
  // Only called when _onInput != nullptr (checked in loop()).
  // In streaming mode this method is never entered — bytes stay in TCP buffer.
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (!_clientActive[i]) continue;
    while (_clients[i].available()) {
      int b = _clients[i].read();
      if (b < 0) break;
      char c = (char)b;
      if (_lineMode) {
        _handleLineInput(c);
      } else {
        _handleCharInput(c);
      }
    }
  }
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_handleLineInput(char c) {
  // CR/LF handling (precise):
  //   '\r'       : mark _lastWasCR, return — do NOT fire yet; wait to see '\n'
  //   '\n' after '\r': skip (already fired on CR) — clear flag
  //   '\n' alone : fire and reset
  //   anything after pending CR (not '\n'): fire pending line, reset, then
  //                                         process c normally
  if (c == '\r') {
    _lastWasCR = true;
    return;  // hold — may be followed by '\n'
  }
  if (c == '\n') {
    if (_lastWasCR) {
      // CR+LF sequence — fire was deferred; do it now, skip the LF.
      _inputBuf[_inputLen] = '\0';
      _onInput(_inputBuf);
      _inputLen = 0;
      _lastWasCR = false;
    } else {
      // Bare LF — fire and reset.
      _inputBuf[_inputLen] = '\0';
      _onInput(_inputBuf);
      _inputLen = 0;
    }
    return;
  }
  if (_lastWasCR) {
    // Bare CR (not followed by LF) — dispatch pending line, then fall through
    // to process c as normal input in the new line.
    _inputBuf[_inputLen] = '\0';
    _onInput(_inputBuf);
    _inputLen = 0;
    _lastWasCR = false;
    // fall through — process c in the new line
  }

  // Backspace: 0x08 (ASCII BS) or 0x7F (DEL) — remove last char, no echo.
  if (c == '\x08' || c == '\x7F') {
    if (_inputLen > 0) _inputLen--;
    return;
  }

  // Bell (0x07) — ignore.
  if (c == '\x07') return;

  // High bytes >= 0x80 — ignore. This covers telnet IAC (0xFF) and any
  // multi-byte telnet negotiation sequences, preventing buffer corruption.
  if ((uint8_t)c >= 0x80) return;

  // Printable ASCII (0x20..0x7E) — append, silently truncate if full.
  if (c >= '\x20' && c < '\x7F') {
    if (_inputLen < SIMPLETELNET_LINE_BUF_LEN - 1) {
      _inputBuf[_inputLen++] = c;
    }
    // else: silent truncation — no crash, no error.
  }
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_handleCharInput(char c) {
  // Char mode: dispatch every byte immediately as a single-char string.
  // Consistent with ESPTelnet char mode — all bytes including control chars
  // are passed through (ref: ESPTelnet.cpp handleInput() non-lineMode branch).
  // Using a local char[2] avoids any String or heap allocation.
  char buf[2] = {c, '\0'};
  _onInput(buf);
}

// -------------------------------------------------------------------------
// Private helpers — utilities
// -------------------------------------------------------------------------
template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_drainClient(uint8_t idx) {
  // Flush OUTGOING data only. Deliberately no delay(), we are in a
  // cooperative scheduler.
  //
  // This used to also read and throw away every pending inbound byte, with the
  // comment "discard any incoming bytes (telnet negotiation)". The loop was
  // unconditional, so it could not tell an IAC sequence from payload. It runs
  // at accept and again at teardown, so a client that pipelines a command with
  // connect() lost that command, and a client that wrote and then closed lost
  // its last one.
  //
  // Streaming consumers (_onInput == nullptr, for example a raw serial bridge)
  // are the reason this matters: _processInput() never runs for them, so the
  // discard loop was the only thing touching their bytes and could only
  // destroy user data. Callback consumers are unaffected because unhandled
  // bytes are already ignored downstream.
  //
  // Reference: ESPTelnetBase.cpp emptyClientStream() had delay(50); we don't.
#if defined(ARDUINO_ARCH_ESP8266)
  // ESP8266: flush(timeout_ms) returns bool, ignore result during drain.
  _clients[idx].flush(_keepAliveInterval);
#else
  _clients[idx].flush();
#endif
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_onWriteError(uint8_t idx) {
  _writeErrors[idx]++;
  if (_writeErrors[idx] >= SIMPLETELNET_MAX_WRITE_ERRORS) {
    _writeErrors[idx] = 0;
    _disconnectClient(idx, true);
  }
}

template<uint8_t MAX_CLIENTS>
void SimpleTelnet<MAX_CLIENTS>::_extractIP(IPAddress addr, char* buf, size_t len) {
  // No String, no toString() — plain snprintf with IPAddress operator[].
  // Works identically on ESP8266 and ESP32.
  snprintf(buf, len, "%d.%d.%d.%d", addr[0], addr[1], addr[2], addr[3]);
}

template<uint8_t MAX_CLIENTS>
bool SimpleTelnet<MAX_CLIENTS>::_hasActiveClient() const {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (_clientActive[i]) return true;
  }
  return false;
}
