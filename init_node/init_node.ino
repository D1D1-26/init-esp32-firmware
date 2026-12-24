/*
 * INIT - Node #1 (ESP32-V1 30P)
 *
 * Inti 1 (loop)    : baca PZEM-004T + 2x DHT22, periksa batas (alarm lokal), hitung fitur turunan, OLED, perintah Serial
 * Inti 0 (netTask) : Wi-Fi, MQTT di atas TLS-PSK, antrean MicroSD
 *
 * Saat jaringan putus, data disimpan di MicroSD (/queue-<node ID>/batch_*.jsonl) lalu dikirim berurutan.
 * File baru dihapus setelah server membalas batch_ack.
 *
 * Batas alarm dan interval diatur dari halaman "Node terdaftar" di web, lalu disimpan di NVS.
 * Jadi alarm lokal tetap memakai batas terakhir walau ESP32 menyala ulang tanpa jaringan.
 */
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <NetworkClientSecure.h>
#include <PZEM004Tv30.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <Wire.h>
#include <deque>
#include <esp_sntp.h>
#include <esp_task_wdt.h>
#include <mbedtls/sha256.h>
#include <sys/time.h>

#include "config.h"

// Data bersama antar-inti. Dideklarasikan di atas karena Arduino menyisipkan prototipe fungsi di sini.
struct Shared {
  char status[12] = "";
  char label[32] = "";
  char reason[64] = "";
  uint32_t statusAt = 0;   // millis() saat status terakhir diterima
  uint32_t bridgeAt = 0;   // millis() saat jembatan USB terakhir membalas
  bool mqtt = false;
  bool sdOk = false;
  int queued = 0;          // jumlah file/data yang menunggu dikirim
  int rssi = 0;
} shared;

/** Pengaturan dari web. Nilai awal di sini hanya dipakai sampai pengaturan pertama diterima. */
struct Limits {
  uint32_t rev = 0;  // sidik jari dari server, dikirim balik supaya server tahu pengaturan ini sudah dipakai
  bool active = true;
  uint16_t intervalS = 3;
  float tempMax = 27, humMin = 20, humMax = 80, voltMin = 205, voltMax = 240;
  float powerMax = 0;  // 0 = tidak diperiksa
  float rocWarn = 0.8;
} limits;

enum Alarm : uint8_t { AL_NONE, AL_BLACKOUT, AL_TEMP, AL_VOLT_LOW, AL_VOLT_HIGH, AL_POWER, AL_HUM_HIGH, AL_HUM_LOW, AL_RISING };
const char* const ALARM_CODE[] = {"", "BLACKOUT", "TEMP_HIGH", "VOLT_LOW", "VOLT_HIGH", "POWER_HIGH", "HUMIDITY_HIGH", "HUMIDITY_LOW", "TEMP_RISING"};
const char* const ALARM_TITLE[] = {"", "PLN PADAM", "PANAS", "TEG. TURUN", "TEG. NAIK", "DAYA LEBIH", "LEMBAP", "KERING", "SUHU NAIK"};

struct Reading {
  float tIn, tOut, rh, dew, roc;
  float volt, amp, watt, va, pf, hz, kwh, vroc;
  const char* sensor;
} now;

/** Satu hasil ukur beserta waktunya. Disimpan padat (sekitar 72 byte) di antrean RAM; JSON dibuat saat dikirim. */
struct Record {
  int64_t at;    // waktu UTC, 0 jika jam belum sinkron saat diukur
  uint32_t ms;   // millis() saat diukur, untuk menghitung waktunya setelah jam sinkron
  uint32_t seq;
  bool onUps;
  Alarm alarm;   // hasil pemeriksaan batas di node ini
  Reading r;
};

// ---------------------------------------------------------------- Pengaturan di NVS
struct Settings {
  String ssid, pass, broker, node, key;
  uint16_t port = 8883;
} cfg;
Preferences prefs;

void loadSettings() {
  prefs.begin("init", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.broker = prefs.getString("broker", "");
  cfg.port = prefs.getUShort("port", 8883);
  cfg.node = prefs.getString("node", "INIT-NODE-01");
  cfg.key = prefs.getString("key", "");
  prefs.end();
}

void saveSetting(const char* name, const String& value) {
  prefs.begin("init", false);
  prefs.putString(name, value);
  prefs.end();
}

// ---------------------------------------------------------------- Data bersama antar-inti
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
QueueHandle_t outbox;      // Record dari loop ke netTask
uint32_t bootId;

Shared snapshot() {
  portENTER_CRITICAL(&mux);
  Shared s = shared;
  portEXIT_CRITICAL(&mux);
  return s;
}
bool recent(uint32_t at, uint32_t limit) { return at != 0 && millis() - at < limit; }

Limits currentLimits() {
  portENTER_CRITICAL(&mux);
  Limits l = limits;
  portEXIT_CRITICAL(&mux);
  return l;
}
uint32_t intervalMs() { return currentLimits().intervalS * 1000UL; }
bool bridgeAlive() { return recent(snapshot().bridgeAt, max(10000UL, intervalMs() * 5 / 2)); }

// ---------------------------------------------------------------- Pengaturan dari web
volatile bool limitsChanged = false;  // loop mengukur ulang saat itu juga

bool sane(const Limits& l) {
  return l.intervalS >= 2 && l.intervalS <= 30 && l.tempMax >= 10 && l.tempMax <= 60 && l.humMin >= 0 && l.humMin < l.humMax &&
         l.humMax <= 100 && l.voltMin >= 80 && l.voltMin < l.voltMax && l.voltMax <= 300 && l.powerMax >= 0 && l.rocWarn > 0;
}

/** Kosong, rusak, atau dari versi lain: pakai nilai awal yang aman. */
void loadLimits() {
  Limits saved;
  Preferences store;
  store.begin("init", true);
  bool ok = store.getBytesLength("limits") == sizeof(saved) && store.getBytes("limits", &saved, sizeof(saved)) == sizeof(saved);
  store.end();
  if (ok && sane(saved)) limits = saved;
}

void applyConfig(JsonVariantConst c) {
  if (c.isNull()) return;
  Limits n, old = currentLimits();
  n.rev = c["rev"] | 0UL;
  if (!n.rev || n.rev == old.rev) return;
  n.active = c["active"] | true;
  n.intervalS = c["sample_interval_s"] | 0;
  n.tempMax = c["temp_limit_c"] | NAN;
  n.humMin = c["humidity_min"] | NAN;
  n.humMax = c["humidity_max"] | NAN;
  n.voltMin = c["volt_min"] | NAN;
  n.voltMax = c["volt_max"] | NAN;
  n.powerMax = c["power_limit_w"] | 0.0f;
  n.rocWarn = c["thermal_roc_warn"] | NAN;
  if (!sane(n)) {
    Serial.println("# Pengaturan dari server tidak masuk akal, diabaikan");
    return;
  }
  portENTER_CRITICAL(&mux);
  limits = n;
  portEXIT_CRITICAL(&mux);
  limitsChanged = true;
  Preferences store;  // ditulis hanya saat isinya berubah, supaya flash awet
  store.begin("init", false);
  bool saved = store.putBytes("limits", &n, sizeof(n)) == sizeof(n);
  store.end();
  Serial.printf("# Pengaturan baru: suhu maks %.1f C, RH %.0f-%.0f%%, %.0f-%.0f V, tiap %u dtk, %s%s\n", n.tempMax, n.humMin, n.humMax,
                n.voltMin, n.voltMax, n.intervalS, n.active ? "aktif" : "NONAKTIF", saved ? "" : " (GAGAL disimpan ke NVS)");
}

// ---------------------------------------------------------------- Waktu (tanpa RTC: dari NTP; jam server hanya cadangan)
volatile bool clockSynced = false;  // false sampai jam disinkronkan sejak menyala; data tetap direkam dan waktunya diisi kemudian

int64_t epochMs() {
  timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}
bool clockReady() { return clockSynced; }

void onNtp(timeval*) {
  if (!clockSynced) Serial.println("# Jam sinkron dengan NTP");
  clockSynced = true;
}

/** Jam dari server: dipakai saat lewat USB, atau saat jaringan memblokir NTP. */
void setClock(int64_t ms) {
  if (ms < 1735689600000LL) return;  // sebelum 1 Januari 2025: pasti salah
  if (llabs(ms - epochMs()) >= 400) {
    timeval tv = {(time_t)(ms / 1000), (suseconds_t)((ms % 1000) * 1000)};
    settimeofday(&tv, nullptr);
  }
  clockSynced = true;
}

/** Isi waktu data yang diukur sebelum jam sinkron: waktu sekarang dikurangi lamanya sejak diukur. */
void stamp(Record& rec) {
  if (!rec.at && clockReady()) rec.at = epochMs() - (uint32_t)(millis() - rec.ms);
}

String isoTime(int64_t ms) {
  time_t s = ms / 1000;
  tm t;
  gmtime_r(&s, &t);
  char out[32];
  size_t n = strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%S", &t);
  snprintf(out + n, sizeof(out) - n, ".%03dZ", (int)(ms % 1000));
  return out;
}

// ---------------------------------------------------------------- Sensor
DHT dhtInlet(PIN_DHT_INLET, DHT22), dhtOutlet(PIN_DHT_OUTLET, DHT22);
PZEM004Tv30 pzem(Serial2, PIN_PZEM_RX, PIN_PZEM_TX);
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
bool oledOk = false;

/** Satu kali gagal baca DHT22 itu wajar, jadi nilai lama dipakai paling lama 2 siklus. */
struct Held {
  float value = NAN;
  int misses = 99;
  float update(float v) {
    if (isnan(v)) {
      if (++misses > 2) value = NAN;
    } else {
      value = v;
      misses = 0;
    }
    return value;
  }
};
Held tIn, hIn, tOut;

std::deque<float> temps;
float prevVolt = NAN, lastKwh = NAN;
bool pzemSeen = false;
uint32_t seq = 0;

float dewPoint(float t, float rh) {
  if (isnan(t) || isnan(rh)) return NAN;
  float g = log(max(rh, 1.0f) / 100) + 17.62f * t / (243.12f + t);
  return 243.12f * g / (17.62f - g);
}

/** Kemiringan garis suhu 60 detik terakhir (minimal 5 data), °C per menit. Rumusnya sama dengan simulator. */
float tempSlope(float t) {
  if (isnan(t)) {
    temps.clear();
    return NAN;
  }
  temps.push_back(t);
  uint32_t interval = intervalMs();
  while (temps.size() > max(5UL, ROC_WINDOW_S * 1000UL / interval)) temps.pop_front();
  int n = temps.size();
  if (n < 5) return 0;
  float mx = (n - 1) / 2.0f, my = 0, num = 0, den = 0;
  for (float v : temps) my += v / n;
  for (int i = 0; i < n; i++) {
    num += (i - mx) * (temps[i] - my);
    den += (i - mx) * (i - mx);
  }
  return num / den * 60000.0f / interval;
}

void readSensors() {
  now.tIn = tIn.update(dhtInlet.readTemperature());
  now.rh = hIn.update(dhtInlet.readHumidity());
  now.tOut = tOut.update(dhtOutlet.readTemperature());
  now.dew = dewPoint(now.tIn, now.rh);
  now.roc = tempSlope(now.tIn);

  // Satu kali gagal baca Modbus bukan berarti padam, jadi dicoba ulang sebelum memutuskan
  float v = pzem.voltage();
  for (int i = 1; pzemSeen && isnan(v) && i < PZEM_TRIES; i++) {
    delay(220);  // pustaka PZEM menyimpan hasil lama selama 200 ms
    v = pzem.voltage();
  }
  if (isnan(v)) {
    now.volt = now.amp = now.watt = now.va = now.pf = now.hz = now.vroc = NAN;
    now.kwh = lastKwh;
    prevVolt = NAN;
    // PZEM mendapat daya komunikasi dari AC: pernah terbaca lalu diam = listrik padam
    now.sensor = !pzemSeen ? "NOT_DETECTED" : "NO_RESPONSE";
    return;
  }
  pzemSeen = true;
  now.volt = v;
  now.amp = pzem.current();
  now.watt = pzem.power();
  now.pf = pzem.pf();
  now.hz = pzem.frequency();
  now.kwh = lastKwh = pzem.energy();
  now.va = now.volt * now.amp;
  now.vroc = isnan(prevVolt) ? 0 : (v - prevVolt) * 1000 / intervalMs();
  prevVolt = v;
  now.sensor = "OK";
}

bool blackout() { return pzemSeen && (isnan(now.volt) || now.volt < 10); }

/** Alarm lokal: batasnya sama dengan server, tetapi diputuskan di sini juga, jadi tetap bekerja tanpa jaringan. */
Alarm alarmNow = AL_NONE;
Alarm checkAlarm() {
  static int rising = 0;
  Limits l = currentLimits();
  rising = !isnan(now.roc) && now.roc >= l.rocWarn ? rising + 1 : 0;
  // Perbandingan dengan NAN selalu salah, jadi sensor yang tidak terbaca tidak memicu alarm batas
  if (blackout()) return AL_BLACKOUT;
  if (now.tIn > l.tempMax) return AL_TEMP;
  if (now.volt < l.voltMin) return AL_VOLT_LOW;
  if (now.volt > l.voltMax) return AL_VOLT_HIGH;
  if (l.powerMax > 0 && now.watt > l.powerMax) return AL_POWER;
  if (now.rh > l.humMax) return AL_HUM_HIGH;
  if (now.rh < l.humMin) return AL_HUM_LOW;
  return rising >= ROC_HITS ? AL_RISING : AL_NONE;
}

void put(JsonObject o, const char* key, float v, int digits) {
  if (isnan(v)) o[key] = nullptr;
  else o[key] = serialized(String(v, digits));
}

String buildPayload(const Record& rec, bool buffered) {
  Shared s = snapshot();
  JsonDocument d;
  d["node_id"] = cfg.node;
  if (rec.at) d["timestamp_utc"] = isoTime(rec.at);
  else d["timestamp_utc"] = nullptr;  // server memakai waktu terimanya
  d["is_buffered_data"] = buffered;
  d["batch_seq_id"] = rec.seq;
  JsonObject h = d["device_health"].to<JsonObject>();
  h["power_source_mode"] = rec.onUps ? "UPS_BACKUP" : "AC_MAINS";
  h["network_link_type"] = buffered ? "OFFLINE" : s.mqtt ? "WIFI" : bridgeAlive() ? "USB_SERIAL" : "OFFLINE";
  if (!buffered && s.rssi < 0) h["wifi_rssi_dbm"] = s.rssi;
  else h["wifi_rssi_dbm"] = nullptr;
  h["pending_queue_files"] = s.queued;
  h["config_rev"] = currentLimits().rev;
  d["edge_anomaly_flag"] = rec.alarm != AL_NONE;
  if (rec.alarm != AL_NONE) d["edge_alarm"] = ALARM_CODE[rec.alarm];
  else d["edge_alarm"] = nullptr;
  JsonObject t = d["rack_thermal"].to<JsonObject>();
  put(t, "temp_inlet_c", rec.r.tIn, 1);
  put(t, "temp_outlet_c", rec.r.tOut, 1);
  put(t, "humidity_inlet_rh", rec.r.rh, 1);
  put(t, "dew_point_c", rec.r.dew, 1);
  put(t, "thermal_roc_c_min", rec.r.roc, 2);
  JsonObject p = d["pre_ups_power"].to<JsonObject>();
  put(p, "ac_voltage_rms", rec.r.volt, 1);
  put(p, "ac_current_rms", rec.r.amp, 3);
  put(p, "active_power_w", rec.r.watt, 1);
  put(p, "apparent_power_va", rec.r.va, 1);
  put(p, "power_factor", rec.r.pf, 2);
  put(p, "ac_frequency_hz", rec.r.hz, 1);
  put(p, "energy_total_kwh", rec.r.kwh, 3);
  put(p, "voltage_roc_v_s", rec.r.vroc, 2);
  p["sensor_status"] = rec.r.sensor;
  String out;
  serializeJson(d, out);
  return out;
}

// ---------------------------------------------------------------- Pesan dari server
void onStatus(const uint8_t* data, size_t len, bool viaUsb) {
  JsonDocument d;
  if (deserializeJson(d, data, len)) return;
  if (viaUsb || !clockReady()) setClock(d["server_time_ms"] | 0LL);
  portENTER_CRITICAL(&mux);
  strlcpy(shared.status, d["status"] | "", sizeof(shared.status));
  strlcpy(shared.label, d["label"] | "", sizeof(shared.label));
  strlcpy(shared.reason, d["reason"] | "", sizeof(shared.reason));
  shared.statusAt = millis() | 1;
  if (viaUsb) shared.bridgeAt = millis() | 1;
  portEXIT_CRITICAL(&mux);
  applyConfig(d["config"]);
}

// ---------------------------------------------------------------- Antrean offline (hanya dipakai netTask)
std::deque<Record> ramQueue;
size_t pendingRam = 0;                  // isi RAM yang sedang dikirim
uint32_t fileFirst = 1, fileLast = 0;  // nomor file tertua dan terbaru
int linesInLast = 0;
volatile bool rebooting = false;
bool sdOk = false;

/** Tiap node punya folder sendiri, supaya kartu yang dipindah ke node lain tidak membuat datanya terkirim (dan terhapus) atas nama node itu. */
String queueDir() { return "/queue-" + cfg.node; }

String queuePath(uint32_t n) {
  char p[24];
  snprintf(p, sizeof(p), "/batch_%08lu.jsonl", (unsigned long)n);
  return queueDir() + p;
}

void failSd(const char* why) {
  Serial.printf("# MicroSD %s, data disimpan di RAM\n", why);
  SD.end();
  sdOk = false;
}

/** Kartu yang kurang daya sering bisa dibaca tetapi gagal ditulis, jadi dianggap OK hanya setelah lolos uji tulis. */
bool probeSd() {
  String path = queueDir() + "/uji.tmp";
  String text;
  while (text.length() < 700) text += "uji tulis INIT ";
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  f.print(text);
  f.close();
  f = SD.open(path, FILE_READ);
  bool ok = f && f.size() == text.length() && f.readString() == text;
  if (f) f.close();
  return ok && SD.remove(path);
}

/**
 * Jika ESP32 menyala ulang tepat saat kartu ditulis, kartu masih menunggu sisa datanya dan tidak menjawab perintah.
 * Byte kosong menghabiskan sisa itu; CRC-nya salah, jadi kartu membuang sektor yang setengah jadi.
 */
void releaseSd() {
  pinMode(PIN_SD_CS, OUTPUT);
  SPI.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_SD_CS, LOW);
  for (int i = 0; i < 600; i++) SPI.transfer(0xFF);
  SPI.transfer(0xFD);  // akhir tulis banyak sektor
  for (int i = 0; i < 600; i++) SPI.transfer(0xFF);
  digitalWrite(PIN_SD_CS, HIGH);
  for (int i = 0; i < 20; i++) SPI.transfer(0xFF);
  SPI.endTransaction();
}

/** Firmware 1.2 memakai satu folder /queue untuk semua node. Ganti namanya sesuai pemilik data di dalamnya. */
void adoptOldQueue() {
  if (!SD.exists("/queue")) return;
  File dir = SD.open("/queue");
  String owner, first = dir.getNextFileName();
  dir.close();
  if (first.length()) {
    File f = SD.open(first, FILE_READ);
    while (f && f.available() && !owner.length()) {
      JsonDocument d;
      if (!deserializeJson(d, f.readStringUntil('\n'))) owner = d["node_id"] | "";
    }
    if (f) f.close();
  }
  if (!owner.length()) owner = cfg.node;
  String target = "/queue-" + owner;
  bool moved = !SD.exists(target) && SD.rename("/queue", target);
  Serial.printf("# Antrean lama milik %s %s\n", owner.c_str(), moved ? "dipisahkan" : "gagal dipisahkan, dibiarkan di /queue");
}

void openQueue() {
  SPI.begin(18, 19, 23, PIN_SD_CS);
  releaseSd();
  sdOk = SD.begin(PIN_SD_CS, SPI, 4000000);
  if (!sdOk) return failSd("tidak terbaca");
  adoptOldQueue();
  if (!SD.exists(queueDir())) SD.mkdir(queueDir());
  if (!probeSd()) return failSd("bisa dibaca tetapi gagal uji tulis");
  uint32_t lo = UINT32_MAX, hi = 0;
  // Cukup baca nama file. openNextFile() membuka tiap file dengan menelusuri folder dari awal: ratusan file butuh lebih dari satu menit
  File dir = SD.open(queueDir());
  uint32_t seen = 0;
  for (String name = dir.getNextFileName(); name.length(); name = dir.getNextFileName()) {
    unsigned long n;
    if (sscanf(name.c_str() + name.lastIndexOf('/') + 1, "batch_%lu.jsonl", &n) == 1) {
      lo = min(lo, (uint32_t)n);
      hi = max(hi, (uint32_t)n);
    }
    if (++seen % 64 == 0) vTaskDelay(1);
  }
  dir.close();
  linesInLast = BATCH_LINES;  // lanjut ke file baru, jangan menambah file lama
  if (hi) {
    fileFirst = lo;
    fileLast = hi;
  } else {
    fileFirst = fileLast + 1;
  }
}

int queueCount() { return (sdOk ? (int)(fileLast + 1 - fileFirst) : 0) + (ramQueue.size() + BATCH_LINES - 1) / BATCH_LINES; }

/** Tambah satu baris ke file antrean. Ukuran file dicek ulang karena kartu yang gagal tulis tidak selalu melapor. */
bool appendSd(const String& line) {
  bool fresh = fileLast < fileFirst || linesInLast >= BATCH_LINES;
  String path = queuePath(fresh ? fileLast + 1 : fileLast);
  File f = SD.open(path, FILE_APPEND);
  if (!f) return false;
  size_t before = f.size();
  f.println(line);
  f.close();
  f = SD.open(path, FILE_READ);
  size_t after = f ? f.size() : 0;
  if (f) f.close();
  if (after != before + line.length() + 2) return false;
  if (fresh) {
    fileLast++;
    linesInLast = 0;
  }
  linesInLast++;
  return true;
}

void enqueue(const Record& rec) {
  if (sdOk && rec.at) {  // data tanpa waktu menunggu di RAM, karena millis() tidak berlaku lagi setelah mati
    if (appendSd(buildPayload(rec, true))) return;
    failSd("gagal ditulis");
  }
  ramQueue.push_back(rec);
  // Data tertua dibuang jika penuh, atau jika memori untuk jabat tangan TLS hampir habis
  if (ramQueue.size() > RAM_QUEUE_MAX || (ramQueue.size() > BATCH_LINES && ESP.getFreeHeap() < 50000)) {
    ramQueue.pop_front();
    if (pendingRam) pendingRam--;
  }
}

/** Baris rusak (listrik mati saat menulis) atau tanpa waktu dibuang. */
String finalizeLine(const String& line) {
  JsonDocument d;
  return deserializeJson(d, line) || d["timestamp_utc"].isNull() ? String() : line;
}

// ---------------------------------------------------------------- Jaringan
NetworkClientSecure tls;
PubSubClient mqtt(tls);
std::deque<Record> unacked;        // sudah dikirim, belum dibalas server
String pendingBatch;               // batch_id yang menunggu batch_ack
bool pendingFromSd = false, batchAcked = false;
uint32_t batchSentAt = 0;
char pskHex[65];
volatile bool wifiUp = false;

void makePsk() {
  uint8_t hash[32];
  mbedtls_sha256((const uint8_t*)cfg.key.c_str(), cfg.key.length(), hash, 0);
  for (int i = 0; i < 32; i++) sprintf(pskHex + i * 2, "%02x", hash[i]);
}

String topic(const char* leaf) { return "init/nodes/" + cfg.node + "/" + leaf; }

void onMessage(char* name, byte* data, unsigned int len) {
  if (topic("status") == name) {
    if (!unacked.empty()) unacked.pop_front();
    onStatus(data, len, false);
    return;
  }
  JsonDocument d;
  if (deserializeJson(d, data, len)) return;
  if (d["type"] == "config") return applyConfig(d["config"]);
  if (d["type"] == "batch_ack" && pendingBatch.length() && pendingBatch == (d["batch_id"] | "")) batchAcked = true;
}

void connectMqtt() {
  tls.stop();
  tls.setPreSharedKey(cfg.node.c_str(), pskHex);
  tls.setHandshakeTimeout(6);
  tls.setConnectionTimeout(3000);
  mqtt.setServer(cfg.broker.c_str(), cfg.port);
  bool ok = mqtt.connect(cfg.node.c_str(), cfg.node.c_str(), cfg.key.c_str(), topic("online").c_str(), 1, true, "offline");
  if (!ok) {
    char err[80] = "";
    tls.lastError(err, sizeof(err));
    Serial.printf("# MQTT %s:%u gagal, kode %d %s\n", cfg.broker.c_str(), cfg.port, mqtt.state(), err);
    return;
  }
  mqtt.subscribe(topic("status").c_str());
  mqtt.subscribe(topic("command").c_str(), 1);
  mqtt.publish(topic("online").c_str(), "online", true);
  Serial.println("# MQTT tersambung lewat TLS-PSK");
}

void sendBatch() {
  std::vector<String> lines;
  pendingFromSd = sdOk && fileFirst <= fileLast;
  if (pendingFromSd) {
    if (fileFirst == fileLast) linesInLast = BATCH_LINES;  // data baru masuk ke file berikutnya
    File f = SD.open(queuePath(fileFirst), FILE_READ);
    while (f && f.available()) {
      String l = finalizeLine(f.readStringUntil('\n'));
      if (l.length()) lines.push_back(l);
    }
    if (f) f.close();
  } else {
    pendingRam = min((size_t)BATCH_LINES, ramQueue.size());
    for (size_t i = 0; i < pendingRam; i++) lines.push_back(buildPayload(ramQueue[i], true));
  }
  pendingBatch = cfg.node + "-" + String(bootId, HEX) + "-" + String(millis());
  batchAcked = lines.empty();        // tidak ada isi yang bisa diselamatkan: langsung buang
  batchSentAt = millis();
  if (lines.empty()) return;

  String head = "{\"batch_id\":\"" + pendingBatch + "\",\"items\":[";
  size_t total = head.length() + 2 + lines.size() - 1;
  for (auto& l : lines) total += l.length();
  mqtt.beginPublish(topic("batch").c_str(), total, false);
  mqtt.print(head);
  for (size_t i = 0; i < lines.size(); i++) {
    if (i) mqtt.print(",");
    mqtt.print(lines[i]);
  }
  mqtt.print("]}");
  mqtt.endPublish();
  Serial.printf("# Mengirim %u data tertunda\n", (unsigned)lines.size());
}

void finishBatch() {
  if (pendingFromSd) {
    SD.remove(queuePath(fileFirst));
    fileFirst++;
  } else {
    for (size_t i = 0; i < pendingRam && !ramQueue.empty(); i++) ramQueue.pop_front();
  }
  pendingBatch = "";
  batchAcked = false;
}

/** MicroSD yang gagal dicoba lagi berkala. Isi RAM tetap di RAM dan dikirim setelah isi kartu. */
void retrySd() {
  static uint32_t last = millis();
  if (sdOk || pendingBatch.length() || millis() - last < SD_RETRY_MS) return;
  openQueue();
  last = millis();
  if (sdOk) Serial.println("# MicroSD bisa ditulis lagi");
}

void onWifiDrop(WiFiEvent_t, WiFiEventInfo_t info) {
  if (!wifiUp) return;
  wifiUp = false;
  auto reason = (wifi_err_reason_t)info.wifi_sta_disconnected.reason;
  Serial.printf("# Wi-Fi putus, alasan %d %s\n", (int)reason, WiFi.disconnectReasonName(reason));
}

/** Pustaka Wi-Fi berhenti mencoba untuk sebagian alasan putus (misalnya hotspot dimatikan), jadi diulang sendiri. */
void keepWifi() {
  static uint32_t lastTry = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiUp) {
      wifiUp = true;
      Serial.printf("# Wi-Fi tersambung, %s\n", WiFi.localIP().toString().c_str());
      configTime(0, 0, "id.pool.ntp.org", "time.google.com", "time.cloudflare.com");  // minta jam sekarang juga
    }
    lastTry = millis();
    return;
  }
  if (millis() - lastTry < WIFI_RETRY_MS) return;
  lastTry = millis();
  Serial.printf("# Menyambung ulang ke Wi-Fi %s\n", cfg.ssid.c_str());
  WiFi.disconnect();
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
}

void netTask(void*) {
  openQueue();
  makePsk();
  mqtt.setCallback(onMessage);
  mqtt.setBufferSize(2048);
  mqtt.setKeepAlive(10);
  mqtt.setSocketTimeout(4);
  bool configured = cfg.ssid.length() && cfg.broker.length() && cfg.key.length();
  if (cfg.ssid.length()) {
    sntp_set_time_sync_notification_cb(onNtp);
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    WiFi.onEvent(onWifiDrop, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  }
  uint32_t lastTry = 0;
  bool wasOnline = false, stamped = false;
  uint32_t onlineSince = 0;

  for (;;) {
    if (cfg.ssid.length()) keepWifi();
    retrySd();
    bool online = configured && WiFi.status() == WL_CONNECTED && mqtt.loop();
    if (wasOnline && !online) {
      // Pesan yang belum dibalas server mungkin hilang. Server mengabaikan data ganda, jadi aman dikirim ulang.
      for (auto& rec : unacked) enqueue(rec);
      unacked.clear();
      pendingBatch = "";
      batchAcked = false;
    }
    wasOnline = online;
    if (!online && configured && WiFi.status() == WL_CONNECTED && millis() - lastTry > (currentLimits().active ? 3000 : 60000)) {  // node nonaktif memang ditolak broker, cukup coba tiap menit
      connectMqtt();
      lastTry = millis();
      wasOnline = online = mqtt.connected();
    }

    if (rebooting) {
      Serial.flush();
      ESP.restart();
    }
    if (!online) onlineSince = millis();
    if (!stamped && clockReady()) {
      for (auto& rec : ramQueue) stamp(rec);
      stamped = true;
    }
    Record item;
    while (xQueueReceive(outbox, &item, 0) == pdTRUE) {
      stamp(item);
      // Tanpa NTP selama 30 detik (diblokir jaringan), data tetap dikirim dan balasan server mengisi jam
      bool timed = item.at || millis() - onlineSince > 30000;
      if (online && timed && mqtt.publish(topic("telemetry").c_str(), buildPayload(item, false).c_str())) {
        unacked.push_back(item);
        if (unacked.size() > 10) unacked.pop_front();
      } else if (!bridgeAlive()) {
        enqueue(item);
      }
    }

    if (online) {
      if (batchAcked) finishBatch();
      else if (pendingBatch.length() && millis() - batchSentAt > 10000) pendingBatch = "";  // kirim ulang
      if (!pendingBatch.length() && clockReady() && queueCount() > 0) sendBatch();
    }

    // RSSI dibaca di luar critical section: WiFi.RSSI() memakai mutex, dan menunggu mutex saat interrupt mati membuat ESP32 reset
    int rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
    int queued = queueCount();
    portENTER_CRITICAL(&mux);
    shared.mqtt = online;
    shared.sdOk = sdOk;
    shared.queued = queued;
    shared.rssi = rssi;
    portEXIT_CRITICAL(&mux);
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ---------------------------------------------------------------- OLED
String show(float v, int digits) { return isnan(v) ? String("--") : String(v, digits); }

String localClock() {
  if (!clockReady()) return "--:--:--";
  time_t s = epochMs() / 1000 + LOCAL_UTC_OFFSET_S;
  tm t;
  gmtime_r(&s, &t);
  char out[12];
  strftime(out, sizeof(out), "%H:%M:%S", &t);
  return out;
}

void draw() {
  if (!oledOk) return;
  Shared s = snapshot();
  Limits l = currentLimits();
  bool fresh = recent(s.statusAt, max(12000UL, intervalMs() * 3));
  const char* title = "NORMAL";
  if (!l.active) title = "NONAKTIF";
  else if (alarmNow != AL_NONE) title = ALARM_TITLE[alarmNow];  // diputuskan sendiri oleh node, tanpa menunggu server
  else if (!fresh) title = "LOKAL";
  else if (!strcmp(s.status, "CRITICAL")) title = "KRITIS";
  else if (!strcmp(s.status, "WARNING")) title = "PERINGATAN";
  bool alarm = !l.active ? false : alarmNow != AL_NONE || (fresh && strcmp(s.status, "NORMAL") && strcmp(s.status, "PENDING"));

  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.print(cfg.node.startsWith("INIT-") ? cfg.node.substring(5, 12) : cfg.node.substring(0, 7));
  oled.setCursor(49, 0);
  oled.print(localClock());
  oled.setCursor(104, 0);
  oled.print(s.mqtt ? "WIFI" : bridgeAlive() ? " USB" : " OFF");
  if (alarm) {
    oled.fillRect(0, 11, 128, 18, SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
  }
  oled.setTextSize(2);
  oled.setCursor(4, 13);
  oled.print(title);
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 33);
  oled.print(show(now.volt, 1) + "V " + show(now.amp, 2) + "A " + show(now.watt, 0) + "W");
  oled.setCursor(0, 44);
  oled.print("In " + show(now.tIn, 1) + "C Out " + show(now.tOut, 1) + "C");
  oled.setCursor(0, 55);
  String why;
  if (alarmNow == AL_TEMP) why = "Suhu " + show(now.tIn, 1) + " > " + show(l.tempMax, 1) + " C";
  else if (alarmNow == AL_VOLT_LOW) why = "Batas min " + show(l.voltMin, 0) + " V";
  else if (alarmNow == AL_VOLT_HIGH) why = "Batas maks " + show(l.voltMax, 0) + " V";
  else if (alarmNow == AL_POWER) why = "Batas rak " + show(l.powerMax, 0) + " W";
  else if (alarmNow == AL_HUM_HIGH) why = "RH " + show(now.rh, 0) + "% > " + show(l.humMax, 0) + "%";
  else if (alarmNow == AL_HUM_LOW) why = "RH " + show(now.rh, 0) + "% < " + show(l.humMin, 0) + "%";
  else if (alarmNow == AL_RISING) why = "Naik " + show(now.roc, 1) + " C/menit";
  bool turn = epochMs() / 3000 % 2;  // alasan alarm dan jumlah antrean tampil bergantian
  if (!l.active) oled.print("Diatur dari web");
  else if (why.length() && (turn || !s.queued)) oled.print(why);
  else if (s.queued) oled.print("Antrean " + String(s.queued) + (s.sdOk ? " file SD" : " blok RAM"));
  else if (alarm && fresh && s.reason[0]) oled.print(String(s.reason).substring(0, 21));
  else oled.print("RH " + show(now.rh, 0) + "% Embun " + show(now.dew, 1) + "C");
  oled.display();
}

// ---------------------------------------------------------------- Perintah Serial
void showInfo() {
  Shared s = snapshot();
  Serial.printf("# INIT firmware %s, node %s\n", FW_VERSION, cfg.node.c_str());
  Serial.printf("# Wi-Fi    : %s, %s\n", cfg.ssid.length() ? cfg.ssid.c_str() : "(belum diisi)",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "tidak tersambung");
  Serial.printf("# Broker   : %s:%u, %s\n", cfg.broker.length() ? cfg.broker.c_str() : "(belum diisi)", cfg.port, s.mqtt ? "tersambung" : "putus");
  Serial.printf("# API key  : %s\n", cfg.key.length() ? "terisi" : "(belum diisi)");
  Serial.printf("# Jam      : %s\n", clockReady() ? (localClock() + " WIB").c_str() : "belum sinkron, waktu data diisi nanti");
  Serial.printf("# MicroSD  : %s, antrean %d\n", s.sdOk ? "OK" : "tidak terbaca atau gagal ditulis", s.queued);
  Serial.printf("# Memori   : %u byte bebas, %u data di RAM\n", (unsigned)ESP.getFreeHeap(), (unsigned)ramQueue.size());
  Limits l = currentLimits();
  Serial.printf("# Batas    : suhu %.1f C, RH %.0f-%.0f%%, %.0f-%.0f V, daya %.0f W, laju %.1f C/menit\n", l.tempMax, l.humMin, l.humMax,
                l.voltMin, l.voltMax, l.powerMax, l.rocWarn);
  Serial.printf("# Node     : %s, tiap %u dtk, pengaturan %lu%s\n", l.active ? "aktif" : "NONAKTIF", l.intervalS, (unsigned long)l.rev,
                l.rev ? "" : " (nilai awal, belum ada dari server)");
  Serial.printf("# Alarm    : %s\n", alarmNow == AL_NONE ? "tidak ada" : ALARM_CODE[alarmNow]);
  Serial.printf("# OLED     : %s\n", oledOk ? "OK" : "tidak terbaca");
  Serial.printf("# DHT22    : inlet %s C, outlet %s C\n", show(now.tIn, 1).c_str(), show(now.tOut, 1).c_str());
  Serial.printf("# PZEM     : %s, %s V\n", now.sensor ? now.sensor : "-", show(now.volt, 1).c_str());
}

void command(String line) {
  line.trim();
  if (line.startsWith("S:")) return onStatus((const uint8_t*)line.c_str() + 2, line.length() - 2, true);
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp), arg = sp < 0 ? "" : line.substring(sp + 1);
  if (cmd == "wifi") {
    int bar = arg.indexOf('|');
    saveSetting("ssid", bar < 0 ? arg : arg.substring(0, bar));
    saveSetting("pass", bar < 0 ? "" : arg.substring(bar + 1));
    Serial.println("# Wi-Fi disimpan. Ketik: reboot");
  } else if (cmd == "broker") {
    int s2 = arg.indexOf(' ');
    saveSetting("broker", s2 < 0 ? arg : arg.substring(0, s2));
    prefs.begin("init", false);
    prefs.putUShort("port", s2 < 0 ? 8883 : arg.substring(s2 + 1).toInt());
    prefs.end();
    Serial.println("# Broker disimpan. Ketik: reboot");
  } else if (cmd == "node" || cmd == "key") {
    saveSetting(cmd.c_str(), arg);
    Serial.println("# " + cmd + " disimpan. Ketik: reboot");
  } else if (cmd == "show") {
    showInfo();
  } else if (cmd == "reboot") {
    Serial.println("# Menyalakan ulang");
    rebooting = true;  // dijalankan netTask, supaya tidak memotong penulisan MicroSD
  } else if (cmd.length()) {
    Serial.println("# Perintah: show | wifi SSID|PASSWORD | broker IP [PORT] | node ID | key APIKEY | reboot");
  }
}

void pollSerial() {
  static String buffer;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      command(buffer);
      buffer = "";
    } else if (c != '\r' && buffer.length() < 900) {
      buffer += c;
    }
  }
}

// ---------------------------------------------------------------- Utama
void setup() {
  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  bootId = esp_random();
  loadSettings();
  loadLimits();
  Wire.begin(21, 22);
  Wire.beginTransmission(OLED_ADDR);
  oledOk = Wire.endTransmission() == 0 && oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  dhtInlet.begin();
  dhtOutlet.begin();
  outbox = xQueueCreate(20, sizeof(Record));
  // Pustaka SD menunggu kartu tanpa jeda. Batas bawaan 5 detik membuat kartu yang lambat me-reset ESP32 sebelum Wi-Fi menyala
  esp_task_wdt_config_t watchdog = {30000, 1 << 0, true};
  esp_task_wdt_reconfigure(&watchdog);
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
  delay(1500);   // DHT22 perlu waktu sejak menyala
}

void loop() {
  static uint32_t next = millis();
  static int64_t shownSecond = -1;
  pollSerial();
  if (limitsChanged) {  // batas baru langsung diperiksa, tidak menunggu giliran berikutnya
    limitsChanged = false;
    temps.clear();
    next = millis();
  }
  if ((int32_t)(millis() - next) < 0) {
    if (epochMs() / 1000 != shownSecond) {  // jam di OLED berjalan tiap detik
      shownSecond = epochMs() / 1000;
      draw();
    }
    delay(5);
    return;
  }
  next += intervalMs();
  readSensors();
  alarmNow = checkAlarm();
  Record rec = {clockReady() ? epochMs() : 0, (uint32_t)millis(), ++seq, blackout(), alarmNow, now};
  Serial.println("T:" + buildPayload(rec, false));
  if (currentLimits().active) xQueueSend(outbox, &rec, 0);
}
