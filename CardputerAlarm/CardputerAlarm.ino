/*
  Cardputer Alarm — PIR + HY-SRF05 + Pushover
  -------------------------------------------
  Board:    M5Cardputer ADV (Arduino IDE: "M5Stack" board package -> M5Cardputer)
  Library:  M5Cardputer (Library Manager, installs M5Unified/M5GFX too)
  Secrets:  copy secrets.h.example -> secrets.h and fill it in (secrets.h is git-ignored)

  WIRING — EXT 2.54-14P header only (official M5Stack Cardputer-Adv pinout)
    PIN LEFT   | PIN RIGHT          Used here
    1  G3      | 2  5VIN            -
    3  G4      | 4  GND             PIR SIG     | GND (PIR + SRF05 + 20k, shared)
    5  G6      | 6  5VOUT           SRF05 Echo  | 5V  (PIR + SRF05, shared)
    7  G40     | 8  G8   (I2C)      -
    9  G14     | 10 G9   (I2C)      -
    11 G39     | 12 G13             -
    13 G5      | 14 G15             SRF05 Trig
    DFRobot PIR V1.0: red -> pin 6 (5VOUT), black -> pin 4 (GND), green -> pin 3 (G4)
    HY-SRF05: Vcc -> pin 6, GND -> pin 4, Trig -> pin 13 (G5),
              Echo -> 10k -> pin 5 (G6), pin 5 -> 20k -> GND, OUT -> not connected
    Do NOT use pin 2 (5VIN) as a power output.

  USAGE
    Disarmed: type PIN + Enter -> exit delay -> ARMED
    Armed:    PIR motion, confirmed by distance change -> ENTRY delay -> ALARM + Pushover
    Any time: PIN + Enter disarms.  Del = backspace.
*/

#include <M5Cardputer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include "secrets.h"   // WIFI_SSID, WIFI_PASS, PO_TOKEN, PO_USER, ALARM_PIN

// ================= CONFIG =================
const int  PIN_PIR   = 4;      // EXT pin 3 (G4)
const int  PIN_TRIG  = 5;      // EXT pin 13 (G5)
const int  PIN_ECHO  = 6;      // EXT pin 5 (G6) - via 10k/20k divider (HY-SRF05 Echo is 5V)
const bool USE_SONAR   = true; // default sonar setting on first boot (U key toggles later)
const bool LOCAL_SIREN = true; // default sound setting on first boot (S key toggles later)

const uint32_t EXIT_DELAY_MS  = 60000; // time to leave; also covers PIR warm-up
const uint32_t ENTRY_DELAY_MS = 20000; // time to type PIN after coming in (0 = instant)
const long     SONAR_DELTA_CM = 25;    // distance change that confirms motion
const uint32_t FOLLOWUP_MS    = 60000; // min gap between "still motion" pushes during ALARM
// ==========================================

enum State { DISARMED, EXIT_DELAY, ARMED, ENTRY_DELAY, ALARM };
State    state = DISARMED;
uint32_t stateSince = 0;

M5Canvas canvas(&M5Cardputer.Display);

String   pinBuf;
String   flashMsg;
uint32_t flashUntil = 0;

bool     pirLast = false;
uint32_t confirmUntil = 0;
long     baselineCm = -1;
long     lastCm = -1;
long     triggerCm = -1;
Preferences prefs;
bool silent = !LOCAL_SIREN;   // runtime: S key toggles (when disarmed), saved in flash
bool useSonar = USE_SONAR;    // runtime: U key toggles (when disarmed), saved in flash; false = PIR alone triggers

uint32_t lastBeep = 0, lastDraw = 0, lastSonarPoll = 0, lastWifiCheck = 0;

// ---- notification queue (one slot, highest priority wins) ----
uint32_t motionCount = 0, lastFollowUp = 0;
String   emergencyReceipt;   // receipt of the last emergency push (to cancel retries)
bool     pend = false;
String   pendMsg;
int      pendPrio = 0;
uint32_t lastTry = 0;

// ---------------------------------------------------------------
String urlEncode(const String& s) {
  const char* hex = "0123456789ABCDEF";
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}

bool sendPushover(const String& msg, int prio) {
  WiFiClientSecure client;
  client.setInsecure();               // no cert pinning; fine for a home alarm
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(client, "https://api.pushover.net/1/messages.json")) return false;
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = "token=" + String(PO_TOKEN) +
                "&user=" + String(PO_USER) +
                "&title=" + urlEncode("Cardputer alarm") +
                "&message=" + urlEncode(msg) +
                "&priority=" + String(prio);
  if (prio == 2) body += "&retry=60&expire=1800&sound=siren"; // repeats until acknowledged
  int code = http.POST(body);
  if (code == 200 && prio == 2) {             // remember receipt so we can cancel retries
    String resp = http.getString();
    int i = resp.indexOf("\"receipt\":\"");
    if (i >= 0) {
      i += 11;
      emergencyReceipt = resp.substring(i, resp.indexOf('"', i));
    }
  }
  http.end();
  return code == 200;
}

bool cancelEmergency() {
  if (emergencyReceipt.isEmpty() || WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  String url = "https://api.pushover.net/1/receipts/" + emergencyReceipt + "/cancel.json";
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = http.POST("token=" + String(PO_TOKEN));
  http.end();
  if (code == 200) emergencyReceipt = "";
  return code == 200;
}

void queueNotify(const String& msg, int prio) {
  if (pend && pendPrio > prio) return; // don't overwrite a more important message
  pendMsg = msg; pendPrio = prio; pend = true; lastTry = 0;
}

void processNotify() {
  if (!pend || WiFi.status() != WL_CONNECTED) return;
  if (lastTry != 0 && millis() - lastTry < 10000) return; // retry every 10 s
  lastTry = millis();
  if (sendPushover(pendMsg, pendPrio)) pend = false;
}

void ensureWifi() {
  if (millis() - lastWifiCheck < 10000) return;
  lastWifiCheck = millis();
  if (WiFi.status() != WL_CONNECTED) WiFi.reconnect();
}

// ---------------- HC-SR04(P), separate TRIG/ECHO ----------------
long readCmOnce() {
  digitalWrite(PIN_TRIG, LOW);  delayMicroseconds(4);
  digitalWrite(PIN_TRIG, HIGH); delayMicroseconds(20);   // >10us; some clones need longer
  digitalWrite(PIN_TRIG, LOW);
  unsigned long us = pulseIn(PIN_ECHO, HIGH, 30000);
  if (us == 0) return -1;
  long cm = us / 58;
  return (cm >= 2 && cm <= 400) ? cm : -1;
}

long readCmMedian() {
  long v[3]; int n = 0;
  for (int i = 0; i < 3; i++) {
    long d = readCmOnce();
    if (d > 0) v[n++] = d;
    delay(60);
  }
  if (n == 0) return -1;
  for (int i = 1; i < n; i++) {            // tiny insertion sort
    long k = v[i]; int j = i - 1;
    while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; }
    v[j + 1] = k;
  }
  return v[n / 2];
}

bool sonarChanged() {
  long d = readCmMedian();
  lastCm = d;
  if (d < 0) return false;                 // no echo: don't treat as motion
  if (baselineCm < 0) { triggerCm = d; return true; } // nothing in range before, something now
  if (labs(d - baselineCm) > SONAR_DELTA_CM) { triggerCm = d; return true; }
  return false;
}

// ---------------- state ----------------
void setState(State s) {
  state = s;
  stateSince = millis();
  confirmUntil = 0;
}

void flash(const String& m) { flashMsg = m; flashUntil = millis() + 1500; }

void goAlarm() {
  setState(ALARM);
  motionCount = 0;
  lastFollowUp = millis();
  String m = "Motion detected!";
  if (useSonar && triggerCm > 0)
    m += " Distance " + (baselineCm > 0 ? String(baselineCm) : String("none")) +
         " -> " + String(triggerCm) + " cm";
  m += " | Batt " + String(M5Cardputer.Power.getBatteryLevel()) + "%";
  queueNotify(m, 2);
}

void triggerIntrusion() {
  if (ENTRY_DELAY_MS == 0) goAlarm();
  else setState(ENTRY_DELAY);
}

void onPinEntered(bool ok) {
  if (!ok) { flash("Wrong PIN"); if (!silent) M5Cardputer.Speaker.tone(300, 300); return; }
  if (state == DISARMED) {
    setState(EXIT_DELAY);
    flash("Arming...");
  } else {
    bool wasAlarm = (state == ALARM);
    setState(DISARMED);
    flash("Disarmed");
    M5Cardputer.Speaker.stop();
    pend = false;                              // drop anything not sent yet
    if (wasAlarm) {
      cancelEmergency();                       // stop Pushover emergency retries
      queueNotify("Alarm disarmed with PIN", 0);
    }
  }
}

void handleKeys() {
  if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) return;
  auto ks = M5Cardputer.Keyboard.keysState();
  for (auto c : ks.word) {
    if (isDigit(c) && pinBuf.length() < 8) pinBuf += c;
    if ((c == 's' || c == 'S') && state == DISARMED) {   // toggle silent mode
      silent = !silent;
      prefs.putBool("silent", silent);
      flash(silent ? "Silent ON" : "Silent OFF");
    }
    if ((c == 'u' || c == 'U') && state == DISARMED) {   // toggle ultrasonic confirmation
      useSonar = !useSonar;
      prefs.putBool("sonar", useSonar);
      lastCm = -1;
      flash(useSonar ? "Sonar ON" : "Sonar OFF");
    }
  }
  if (ks.del && pinBuf.length()) pinBuf.remove(pinBuf.length() - 1);
  if (ks.enter) { onPinEntered(pinBuf == ALARM_PIN); pinBuf = ""; }
  if (!silent) M5Cardputer.Speaker.tone(4000, 15); // key click
}

const char* wifiReason() {
  switch (WiFi.status()) {
    case WL_CONNECTED:      return "WiFi OK  ";
    case WL_NO_SSID_AVAIL:  return "WiFi:no SSID  ";   // name wrong or 5 GHz only
    case WL_CONNECT_FAILED: return "WiFi:bad pass  ";
    case WL_IDLE_STATUS:    return "WiFi:conn..  ";
    case WL_DISCONNECTED:   return "WiFi:disc  ";
    default:                return "WiFi:--  ";
  }
}

// ---------------- display ----------------
void draw() {
  uint32_t now = millis();
  uint16_t bg = BLACK, col = WHITE;
  String title, big, hint;
  int W = canvas.width(), H = canvas.height();

  switch (state) {
    case DISARMED:    title = "DISARMED"; col = GREEN;  hint = "PIN+Enter = arm  S = mute  U = sonar"; break;
    case EXIT_DELAY:  title = "ARMING";   col = YELLOW; hint = "Leave now";
                      big = String((EXIT_DELAY_MS - (now - stateSince)) / 1000 + 1) + "s"; break;
    case ARMED:       title = "ARMED";    col = RED;    hint = "PIN+Enter = disarm"; break;
    case ENTRY_DELAY: title = "ENTRY";    col = ORANGE; hint = "Enter PIN!";
                      big = String((ENTRY_DELAY_MS - (now - stateSince)) / 1000 + 1) + "s"; break;
    case ALARM:       title = "ALARM!";   col = WHITE;  hint = "PIN+Enter = disarm";
                      if ((now / 400) % 2) bg = RED;
                      big = pend ? "sending.." : "push sent"; break;
  }

  canvas.fillSprite(bg);
  canvas.setTextDatum(top_center);

  // big status (left) + countdown (right, same row)
  bool countdown = (state == EXIT_DELAY || state == ENTRY_DELAY);
  canvas.setTextColor(col);
  canvas.setTextSize(4);                       // 24x32 px per char
  canvas.setTextDatum(countdown ? top_left : top_center);
  canvas.drawString(title, countdown ? 6 : W / 2, 10);
  if (countdown) {
    canvas.setTextColor(WHITE);
    canvas.setTextSize(3);
    canvas.setTextDatum(top_right);
    canvas.drawString(big, W - 6, 14);
  } else if (big.length()) {                   // ALARM: push state in hint line
    hint = big;
  }
  canvas.setTextDatum(top_center);

  // big info row (size 3): PIR left, distance right
  canvas.setTextSize(3);
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  bool pirNow = digitalRead(PIN_PIR);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(pirNow ? ORANGE : WHITE);
  canvas.drawString(String("PIR ") + (pirNow ? "1" : "0"), 6, 50);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(WHITE);
  String dist = (lastCm > 0 ? String(lastCm) : String("--"));
  if (!useSonar)
    dist = "OFF";
  else if (state != DISARMED && state != EXIT_DELAY)     // baseline exists once armed
    dist += "/" + (baselineCm > 0 ? String(baselineCm) : String("--"));
  else
    dist += "cm";
  canvas.drawString(dist, W - 6, 50);

  // PIN stars (only while typing)
  if (pinBuf.length()) {
    String stars;
    for (size_t i = 0; i < pinBuf.length(); i++) stars += '*';
    canvas.setTextDatum(top_center);
    canvas.setTextColor(CYAN);
    canvas.drawString(stars, W / 2, 84);
  }

  // two small bottom lines: status (WiFi left, mute + battery right), then key hint
  canvas.setTextSize(1);                       // 6x8 px per char
  canvas.setTextDatum(bottom_left);
  canvas.setTextColor(wifiOk ? GREEN : RED);
  canvas.drawString(wifiReason(), 4, H - 16);
  String right = String(silent ? "MUTE  " : "") + "Batt " + String(M5Cardputer.Power.getBatteryLevel()) + "%";
  canvas.setTextDatum(bottom_right);
  canvas.setTextColor(LIGHTGREY);
  canvas.drawString(right, W - 4, H - 16);
  canvas.setTextDatum(bottom_left);
  canvas.drawString(hint, 4, H - 4);

  // flash message (wrong PIN, armed...)
  if (now < flashUntil) {
    canvas.fillRoundRect(20, 44, W - 40, 40, 6, NAVY);
    canvas.setTextColor(WHITE);
    canvas.setTextSize(2);
    canvas.setTextDatum(middle_center);
    canvas.drawString(flashMsg, W / 2, 64);
  }
  canvas.setTextDatum(top_left);
  canvas.pushSprite(0, 0);
}

// ---------------------------------------------------------------
void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);
  // Landscape. M5GFX >= 0.3 builds the Cardputer's landscape offset into the panel
  // (rotation 0 = landscape); older versions needed setRotation(1). Handle both.
  M5Cardputer.Display.setRotation(1);
  if (M5Cardputer.Display.width() < M5Cardputer.Display.height())
    M5Cardputer.Display.setRotation(0);
  M5Cardputer.Speaker.setVolume(200);
  prefs.begin("alarm", false);
  silent = prefs.getBool("silent", !LOCAL_SIREN);
  useSonar = prefs.getBool("sonar", USE_SONAR);
  canvas.createSprite(M5Cardputer.Display.width(), M5Cardputer.Display.height());

  pinMode(PIN_PIR, INPUT_PULLDOWN);
  pinMode(PIN_TRIG, OUTPUT);
  digitalWrite(PIN_TRIG, LOW);
  pinMode(PIN_ECHO, INPUT);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  setState(DISARMED);
}

void loop() {
  M5Cardputer.update();
  handleKeys();
  ensureWifi();

  uint32_t now = millis();
  bool pir = digitalRead(PIN_PIR);

  switch (state) {
    case DISARMED:
      break;

    case EXIT_DELAY:
      if (now - stateSince >= EXIT_DELAY_MS) {
        baselineCm = useSonar ? readCmMedian() : -1;
        setState(ARMED);
        if (!silent) M5Cardputer.Speaker.tone(2500, 300);
        queueNotify("Alarm armed", -1);
      }                                     // silent countdown, single beep when armed
      break;

    case ARMED:
      if (pir) confirmUntil = now + 2000;   // keep confirm window open while PIR is high
      if (confirmUntil && now < confirmUntil) {
        if (!useSonar || sonarChanged()) triggerIntrusion();
      } else {
        confirmUntil = 0;
      }
      break;

    case ENTRY_DELAY:
      if (now - stateSince >= ENTRY_DELAY_MS) {
        goAlarm();
      } else if (!silent && now - lastBeep > 1000) {
        lastBeep = now; M5Cardputer.Speaker.tone(1500, 80);
      }
      break;

    case ALARM:
      if (pir && !pirLast) {                  // new PIR detection while alarm is running
        motionCount++;
        if (now - lastFollowUp >= FOLLOWUP_MS) {
          lastFollowUp = now;
          String m = "Still motion! " + String(motionCount) + "x since alarm, " +
                     String((now - stateSince) / 60000) + " min ago";
          if (useSonar && lastCm > 0) m += ", dist " + String(lastCm) + " cm";
          queueNotify(m, 1);                  // high priority, no repeats
        }
      }
      if (!silent && now - lastBeep > 500) {
        lastBeep = now;
        M5Cardputer.Speaker.tone(((now / 500) % 2) ? 2800 : 2000, 450);
      }
      break;
  }
  pirLast = pir;

  // live distance readout (handy for aiming the sensor) when not confirming
  if (useSonar && confirmUntil == 0 && now - lastSonarPoll > 1000) {
    lastSonarPoll = now;
    lastCm = readCmOnce();
  }

  processNotify();

  if (now - lastDraw > 200) { lastDraw = now; draw(); }
}
