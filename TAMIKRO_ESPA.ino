/*
  ====================================================================
  SISTEM FERMENTASI TEMPE PINTAR - ESP32-A (STABIL v4)
  - Kipas & Servo Ventilasi (0 deg Tutup / 50 deg Buka) dipengaruhi Suhu
  - Sensor IR Pintu: dibuka saat AUTO -> buzzer bib-bib-bib 3 detik lalu berhenti
  - Kendali 2 arah via Firebase dengan konfirmasi ack_cmd
  - All-Off Interlock saat masuk MODE MANUAL
  - Kalibrasi batas dari web + simpan NVS
  - Logger offline-first (MicroSD CSV + Firebase)
  - v4: alasan reset (brownout/panic/watchdog) dicatat saat SISTEM_START
    agar penyebab mode kembali AUTO bisa dilacak dari log
  ====================================================================
*/
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <time.h>
#include <SPI.h>
#include <SD.h>
#include <DHT.h>
#include <ESP32Servo.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

// ---------------------- KONFIGURASI WI-FI & FIREBASE ----------------------
const char* WIFI_SSID     = "DARMAWAN";
const char* WIFI_PASS     = "87654321";
const char* FIREBASE_HOST = "https://fermentasitempe-bd90c-default-rtdb.asia-southeast1.firebasedatabase.app";
const char* FIREBASE_AUTH = "zshwL61y76Etplu3h3ZzThE28EceWWmxJQzK17u6";

// ---------------------- DEFINISI PIN ESP32-A ----------------------
#define PIN_DHT       4
#define DHTTYPE       DHT22
#define PIN_IR        34
#define PIN_RELAY     25
#define PIN_KIPAS     26
#define PIN_SERVO     27
#define PIN_BUZZER    13

#define LED_AUTO      18
#define LED_ALARM     19
#define LED_MANUAL    23

#define SD_SCK        14
#define SD_MISO       33
#define SD_MOSI       15
#define SD_CS         5

#define RX2_PIN       16
#define TX2_PIN       17

// ---------------------- PARAMETER FERMENTASI (BISA DIUBAH DARI WEB) ----------------------
float suhuMin          = 30.0;
float suhuTargetOff    = 31.8;
float suhuBuangPanas   = 32.5;
float humMax           = 85.0;
float suhuBahayaAtas   = 35.0;
float suhuBahayaBawah  = 27.0;

const int SERVO_TUTUP  = 0;
const int SERVO_BUKA   = 50;

// Interval (ms)
const unsigned long INTERVAL_LOG_MS       = 5000;
const unsigned long INTERVAL_SYNC_MIN_MS  = 800;
const unsigned long INTERVAL_CMD_MS       = 1500;
const unsigned long INTERVAL_CFG_MS       = 30000;
const unsigned long INTERVAL_WIFI_CEK_MS  = 15000;
const unsigned long INTERVAL_DHT_MS       = 2000;
const unsigned long INTERVAL_HEALTH_MS    = 60000;
const unsigned long INTERVAL_LCD_MS       = 1500;
const unsigned long TIMEOUT_MANUAL_MS     = 600000;   // Kembali AUTO bila idle 10 menit
const unsigned long DURASI_BUZZER_PINTU   = 3000;
const unsigned long JEDA_FIREBASE_GAGAL   = 10000;
const unsigned long UMUR_PERINTAH_MS      = 60000;    // Perintah web lebih lama dari ini diabaikan

// Pemeriksaan memori: restart hanya bila blok terbesar di bawah batas
// selama HEALTH_MAX_GAGAL pengecekan berturut-turut
const uint32_t HEAP_BLOK_MINIMUM   = 16000;
const int      HEALTH_MAX_GAGAL    = 5;

DHT dht(PIN_DHT, DHTTYPE);
Servo katupServo;
Preferences prefs;
WiFiClientSecure tlsClient;
HTTPClient httpClient;

// ---------------------- VARIABEL STATUS SISTEM ----------------------
float suhu = 30.0;
float kelembapan = 80.0;
bool sensorDhtOk = false;

bool modeManual = false;
String sumberMode = "AUTO_SYSTEM";
bool pintuTerbuka = false;
bool pintuTerbukaSebelumnya = false;

bool statusHeater = false;
bool statusKipas = false;
int  sudutServo = SERVO_TUTUP;
bool manualBuzzer = false;

bool alarmPintuPaksa = false;
bool alarmIklim = false;
bool alarmDibungkam = false;
unsigned long waktuBuzzerPintu = 0;

bool sdTersedia = false;
bool perluSyncCepat = false;

String lastCmdId = "";
String lastCfgId = "";

unsigned long waktuLogTerakhir = 0;
unsigned long waktuSyncTerakhir = 0;
unsigned long waktuCmdTerakhir = 0;
unsigned long waktuCfgTerakhir = 0;
unsigned long waktuWifiTerakhir = 0;
unsigned long waktuAktivitasManual = 0;
unsigned long waktuKirimLcd = 0;
unsigned long waktuDhtTerakhir = 0;
unsigned long waktuHealthTerakhir = 0;

int gagalFirebaseBerturut = 0;
unsigned long jedaFirebaseSampai = 0;
int healthGagalBerturut = 0;

// ---------------------- PARSER JSON SEDERHANA ----------------------
String ekstrakJsonString(String json, String key) {
  String cari = "\"" + key + "\":";
  int idx = json.indexOf(cari);
  if (idx == -1) return "";
  int start = idx + cari.length();
  while (start < (int)json.length() && (json[start] == ' ' || json[start] == '\"')) {
    if (json[start] == '\"') {
      start++;
      int end = json.indexOf('\"', start);
      if (end == -1) return "";
      return json.substring(start, end);
    }
    start++;
  }
  int end = start;
  while (end < (int)json.length() && json[end] != ',' && json[end] != '}') end++;
  String hasil = json.substring(start, end);
  hasil.trim();
  return hasil;
}

float ekstrakJsonFloat(String json, String key, float defaultVal) {
  String val = ekstrakJsonString(json, key);
  if (val.length() == 0 || val == "null") return defaultVal;
  return val.toFloat();
}

// ---------------------- NVS ----------------------
void muatKonfigurasiNVS() {
  prefs.begin("tempe_cfg", true);
  suhuMin         = prefs.getFloat("s_min", 30.0);
  suhuTargetOff   = prefs.getFloat("s_off", 31.8);
  suhuBuangPanas  = prefs.getFloat("s_panas", 32.5);
  humMax          = prefs.getFloat("h_max", 85.0);
  suhuBahayaAtas  = prefs.getFloat("s_atas", 35.0);
  suhuBahayaBawah = prefs.getFloat("s_bawah", 27.0);
  lastCfgId       = prefs.getString("cfg_id", "");
  prefs.end();
}

void simpanKonfigurasiNVS() {
  prefs.begin("tempe_cfg", false);
  prefs.putFloat("s_min", suhuMin);
  prefs.putFloat("s_off", suhuTargetOff);
  prefs.putFloat("s_panas", suhuBuangPanas);
  prefs.putFloat("h_max", humMax);
  prefs.putFloat("s_atas", suhuBahayaAtas);
  prefs.putFloat("s_bawah", suhuBahayaBawah);
  prefs.putString("cfg_id", lastCfgId);
  prefs.end();
}

// ---------------------- WAKTU ----------------------
String ambilWaktuSekarang() {
  struct tm timeinfo;
  if (WiFi.status() == WL_CONNECTED && getLocalTime(&timeinfo, 20)) {
    char buf[25];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
    return String(buf);
  }
  unsigned long detik = millis() / 1000;
  char buf[25];
  sprintf(buf, "OFFLINE_%02lu:%02lu:%02lu", detik / 3600, (detik % 3600) / 60, detik % 60);
  return String(buf);
}

// ---------------------- MICROSD ----------------------
void tulisKeSD(String namaFile, String barisData) {
  if (!sdTersedia) return;
  File file = SD.open(namaFile, FILE_APPEND);
  if (file) {
    file.println(barisData);
    file.close();
  }
}

// ---------------------- FIREBASE ----------------------
String buatUrlFirebase(String path) {
  return String(FIREBASE_HOST) + path + "?auth=" + String(FIREBASE_AUTH);
}

bool firebaseSiap() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (millis() < jedaFirebaseSampai) return false;
  return true;
}

void catatHasilFirebase(bool berhasil) {
  if (berhasil) {
    gagalFirebaseBerturut = 0;
    return;
  }
  gagalFirebaseBerturut++;
  if (gagalFirebaseBerturut >= 3) {
    gagalFirebaseBerturut = 0;
    jedaFirebaseSampai = millis() + JEDA_FIREBASE_GAGAL;
    Serial.println("[FIREBASE] 3 gagal berturut-turut, jeda 10 detik");
  }
}

int kirimFirebase(String path, String method, String payload) {
  if (!firebaseSiap()) return -1;
  httpClient.setTimeout(2000);
  if (!httpClient.begin(tlsClient, buatUrlFirebase(path))) {
    catatHasilFirebase(false);
    return -1;
  }
  httpClient.addHeader("Content-Type", "application/json");
  int code;
  if (method == "PUT")        code = httpClient.PUT(payload);
  else if (method == "PATCH") code = httpClient.sendRequest("PATCH", payload);
  else                        code = httpClient.POST(payload);
  httpClient.end();
  catatHasilFirebase(code >= 200 && code < 300);
  return code;
}

String bacaFirebase(String path) {
  if (!firebaseSiap()) return "";
  httpClient.setTimeout(2000);
  if (!httpClient.begin(tlsClient, buatUrlFirebase(path))) {
    catatHasilFirebase(false);
    return "";
  }
  int code = httpClient.GET();
  String payload = "";
  if (code == 200) payload = httpClient.getString();
  httpClient.end();
  catatHasilFirebase(code == 200);
  return payload;
}

void catatKejadian(String jenis, String detail) {
  String waktu = ambilWaktuSekarang();
  Serial.println("[EVENT] " + waktu + " | " + jenis + " : " + detail);
  tulisKeSD("/LOG_KEJADIAN.CSV", waktu + "," + jenis + "," + detail);
  String json = "{\"waktu\":\"" + waktu + "\",\"jenis\":\"" + jenis + "\",\"detail\":\"" + detail + "\"}";
  kirimFirebase("/tempe/log_kejadian.json", "POST", json);
}

// ---------------------- ALASAN RESET ----------------------
String teksAlasanReset() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "Daya dinyalakan";
    case ESP_RST_SW:        return "Restart perangkat lunak";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (tegangan drop)";
    case ESP_RST_PANIC:     return "PANIC (crash)";
    case ESP_RST_INT_WDT:   return "WATCHDOG interrupt";
    case ESP_RST_TASK_WDT:  return "WATCHDOG task";
    case ESP_RST_WDT:       return "WATCHDOG lain";
    case ESP_RST_DEEPSLEEP: return "Bangun dari deep sleep";
    case ESP_RST_EXT:       return "Reset eksternal";
    default:                return "Tidak diketahui";
  }
}

// ---------------------- AKTUATOR & MODE ----------------------
bool buzzerSedangMenyala() {
  if (modeManual) return manualBuzzer;
  if (alarmPintuPaksa && !alarmDibungkam) {
    unsigned long t = millis() - waktuBuzzerPintu;
    if (t < DURASI_BUZZER_PINTU) return ((t / 150) % 2 == 0);
    alarmPintuPaksa = false;
    return false;
  }
  if (alarmIklim && !alarmDibungkam) return ((millis() / 1000) % 2 == 0);
  return false;
}

void terapkanAktuator() {
  digitalWrite(PIN_RELAY, statusHeater ? HIGH : LOW);
  digitalWrite(PIN_KIPAS, statusKipas ? HIGH : LOW);
  katupServo.write(sudutServo);

  digitalWrite(LED_AUTO, !modeManual ? HIGH : LOW);
  digitalWrite(LED_MANUAL, modeManual ? HIGH : LOW);

  bool bz = buzzerSedangMenyala();
  bool adaAlarmVisual = modeManual ? manualBuzzer : (alarmPintuPaksa || alarmIklim);
  digitalWrite(LED_ALARM, adaAlarmVisual ? HIGH : LOW);
  digitalWrite(PIN_BUZZER, bz ? HIGH : LOW);
}

void masukModeManual(String sumberAkses) {
  modeManual           = true;
  sumberMode           = sumberAkses;
  statusHeater         = false;
  statusKipas          = false;
  sudutServo           = SERVO_TUTUP;
  manualBuzzer         = false;
  alarmPintuPaksa      = false;
  alarmIklim           = false;
  alarmDibungkam       = true;
  waktuAktivitasManual = millis();

  terapkanAktuator();
  perluSyncCepat = true;
  catatKejadian("MODE_MANUAL", "Akses via " + sumberAkses + " (Semua aktuator di-reset OFF)");
  Serial2.println("MSG|MODE MANUAL ON|SEMUA AKTUATOR OFF");
}

void masukModeAuto(String alasan) {
  modeManual             = false;
  sumberMode             = "AUTO_SYSTEM";
  manualBuzzer           = false;
  alarmPintuPaksa        = false;
  alarmDibungkam         = false;
  pintuTerbukaSebelumnya = pintuTerbuka;

  terapkanAktuator();
  perluSyncCepat = true;
  catatKejadian("MODE_AUTO", alasan);
  Serial2.println("MSG|MODE AUTO AKTIF|KENDALI OTOMATIS");
}

// ---------------------- PERINTAH DARI WEB ----------------------
bool perintahMasihSegar(String cmdId) {
  time_t sekarangDetik = time(nullptr);
  if (sekarangDetik < 1600000000) return true;   // Jam NTP belum sinkron, jangan blokir
  unsigned long long idMs = strtoull(cmdId.c_str(), NULL, 10);
  long long selisih = (long long)sekarangDetik * 1000LL - (long long)idMs;
  if (selisih < 0) selisih = -selisih;
  return selisih <= (long long)UMUR_PERINTAH_MS;
}

void cekPerintahDariWeb() {
  String res = bacaFirebase("/tempe/kontrol_web.json");
  if (res.length() == 0 || res == "null") return;

  String cmdId = ekstrakJsonString(res, "cmd_id");
  if (cmdId.length() == 0 || cmdId == "null" || cmdId == lastCmdId) return;

  // Saat pertama kali membaca setelah boot, catat ID-nya saja (jangan dijalankan)
  if (lastCmdId == "") {
    lastCmdId = cmdId;
    return;
  }
  lastCmdId = cmdId;

  if (!perintahMasihSegar(cmdId)) {
    Serial.println("[WEB CMD] Diabaikan, perintah lama: " + cmdId);
    return;
  }

  String aksi  = ekstrakJsonString(res, "aksi");
  String nilai = ekstrakJsonString(res, "nilai");
  Serial.println("[WEB CMD] Aksi: " + aksi + " | Nilai: " + nilai);

  if (aksi == "SET_MODE") {
    if (nilai == "MANUAL" && !modeManual) {
      masukModeManual("WEB_DASHBOARD");
    } else if (nilai == "AUTO" && modeManual) {
      masukModeAuto("Diaktifkan via Web Dashboard");
    }
  }
  else if (modeManual) {
    waktuAktivitasManual = millis();
    if (aksi == "HEATER") {
      statusHeater = (nilai == "ON");
      catatKejadian("WEB_HEATER", statusHeater ? "ON" : "OFF");
      Serial2.println(statusHeater ? "MSG|WEB: HEATER ON|MANUAL OVERRIDE" : "MSG|WEB: HEATER OFF|MANUAL OVERRIDE");
    }
    else if (aksi == "KIPAS") {
      statusKipas = (nilai == "ON");
      catatKejadian("WEB_KIPAS", statusKipas ? "ON" : "OFF");
      Serial2.println(statusKipas ? "MSG|WEB: KIPAS ON|MANUAL OVERRIDE" : "MSG|WEB: KIPAS OFF|MANUAL OVERRIDE");
    }
    else if (aksi == "SERVO") {
      sudutServo = (nilai == "BUKA") ? SERVO_BUKA : SERVO_TUTUP;
      catatKejadian("WEB_SERVO", sudutServo == SERVO_BUKA ? "BUKA_50" : "TUTUP_0");
      Serial2.println(sudutServo == SERVO_BUKA ? "MSG|WEB: SERVO BUKA|50 DERAJAT" : "MSG|WEB: SERVO TUTUP|0 DERAJAT");
    }
    else if (aksi == "ALARM") {
      manualBuzzer = (nilai == "ON");
      catatKejadian("WEB_ALARM", manualBuzzer ? "BUZZER_ON" : "BUZZER_OFF");
      Serial2.println(manualBuzzer ? "MSG|WEB: ALARM ON|TES BUZZER" : "MSG|WEB: ALARM OFF|AMAN");
    }
    terapkanAktuator();
    perluSyncCepat = true;
  }
}

// ---------------------- KONFIGURASI BATAS DARI WEB ----------------------
void cekKonfigurasiDariWeb() {
  String res = bacaFirebase("/tempe/konfigurasi.json");
  if (res.length() == 0) return;

  if (res == "null") {
    String initCfg = "{";
    initCfg += "\"cfg_id\":\"INIT_DEFAULT\",";
    initCfg += "\"suhu_min\":" + String(suhuMin, 1) + ",";
    initCfg += "\"suhu_target_off\":" + String(suhuTargetOff, 1) + ",";
    initCfg += "\"suhu_buang_panas\":" + String(suhuBuangPanas, 1) + ",";
    initCfg += "\"hum_max\":" + String(humMax, 1) + ",";
    initCfg += "\"suhu_bahaya_atas\":" + String(suhuBahayaAtas, 1) + ",";
    initCfg += "\"suhu_bahaya_bawah\":" + String(suhuBahayaBawah, 1);
    initCfg += "}";
    kirimFirebase("/tempe/konfigurasi.json", "PUT", initCfg);
    return;
  }

  String cfgId = ekstrakJsonString(res, "cfg_id");
  if (cfgId.length() > 0 && cfgId != "null" && cfgId != lastCfgId) {
    suhuMin         = ekstrakJsonFloat(res, "suhu_min", suhuMin);
    suhuTargetOff   = ekstrakJsonFloat(res, "suhu_target_off", suhuTargetOff);
    suhuBuangPanas  = ekstrakJsonFloat(res, "suhu_buang_panas", suhuBuangPanas);
    humMax          = ekstrakJsonFloat(res, "hum_max", humMax);
    suhuBahayaAtas  = ekstrakJsonFloat(res, "suhu_bahaya_atas", suhuBahayaAtas);
    suhuBahayaBawah = ekstrakJsonFloat(res, "suhu_bahaya_bawah", suhuBahayaBawah);
    lastCfgId       = cfgId;

    simpanKonfigurasiNVS();
    catatKejadian("UBAH_BATAS_WEB", "Min:" + String(suhuMin,1) + " Off:" + String(suhuTargetOff,1) + " Max:" + String(suhuBuangPanas,1) + " RH:" + String(humMax,0));
    Serial2.println("MSG|BATAS DIPERBARUI|TERSINKRON WEB");
    perluSyncCepat = true;
  }
}

// ---------------------- UART DARI ESP32-B ----------------------
void prosesUartDariB() {
  if (!Serial2.available()) return;
  String cmd = Serial2.readStringUntil('\n');
  cmd.trim();
  if (cmd.length() == 0) return;

  if (cmd.startsWith("AUTH_OK:")) {
    masukModeManual(cmd.substring(8));
  }
  else if (cmd.startsWith("AUTH_FAIL:")) {
    catatKejadian("AKSES_DITOLAK", cmd.substring(10));
    digitalWrite(LED_ALARM, HIGH);
    digitalWrite(PIN_BUZZER, HIGH);
    delay(200);
    digitalWrite(PIN_BUZZER, LOW);
  }
  else if (cmd.startsWith("KEY:") && modeManual && cmd.length() >= 5) {
    waktuAktivitasManual = millis();
    char k = cmd.charAt(4);

    if (k == '1') {
      statusHeater = !statusHeater;
      catatKejadian("KEYPAD_HEATER", statusHeater ? "ON" : "OFF");
      Serial2.println(statusHeater ? "MSG|HEATER: ON|MANUAL KEYPAD" : "MSG|HEATER: OFF|MANUAL KEYPAD");
    }
    else if (k == '2') {
      statusKipas = !statusKipas;
      catatKejadian("KEYPAD_KIPAS", statusKipas ? "ON" : "OFF");
      Serial2.println(statusKipas ? "MSG|KIPAS: ON|MANUAL KEYPAD" : "MSG|KIPAS: OFF|MANUAL KEYPAD");
    }
    else if (k == '3') {
      sudutServo = (sudutServo == SERVO_TUTUP) ? SERVO_BUKA : SERVO_TUTUP;
      catatKejadian("KEYPAD_SERVO", sudutServo == SERVO_BUKA ? "BUKA_50" : "TUTUP_0");
      Serial2.println(sudutServo == SERVO_BUKA ? "MSG|VENTILASI: BUKA|SERVO 50 DERAJAT" : "MSG|VENTILASI:TUTUP|SERVO 0 DERAJAT");
    }
    else if (k == '4') {
      manualBuzzer = !manualBuzzer;
      catatKejadian("KEYPAD_ALARM", manualBuzzer ? "ON" : "OFF");
      Serial2.println(manualBuzzer ? "MSG|ALARM: ON|MANUAL KEYPAD" : "MSG|ALARM: OFF|MANUAL KEYPAD");
    }
    else if (k == 'D') {
      masukModeAuto("Dikunci via tombol D Keypad");
    }
    terapkanAktuator();
    perluSyncCepat = true;
  }
}

// ---------------------- JSON STATUS (SATU PAKET) ----------------------
String buatJsonStatus(String waktu, String stPintu, String stMode, String stAlarm) {
  String json = "{";
  json += "\"waktu\":\"" + waktu + "\",";
  json += "\"suhu\":" + String(suhu, 1) + ",";
  json += "\"kelembapan\":" + String(kelembapan, 1) + ",";
  json += "\"pintu\":\"" + stPintu + "\",";
  json += "\"heater\":" + String(statusHeater ? "true" : "false") + ",";
  json += "\"kipas\":" + String(statusKipas ? "true" : "false") + ",";
  json += "\"servo\":" + String(sudutServo) + ",";
  json += "\"buzzer\":" + String(buzzerSedangMenyala() ? "true" : "false") + ",";
  json += "\"mode\":\"" + stMode + "\",";
  json += "\"sumber_mode\":\"" + sumberMode + "\",";
  json += "\"alarm\":\"" + stAlarm + "\",";
  json += "\"ack_cmd\":\"" + lastCmdId + "\",";
  json += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
  json += "\"suhu_min\":" + String(suhuMin, 1) + ",";
  json += "\"suhu_target_off\":" + String(suhuTargetOff, 1) + ",";
  json += "\"suhu_buang_panas\":" + String(suhuBuangPanas, 1) + ",";
  json += "\"hum_max\":" + String(humMax, 1) + ",";
  json += "\"suhu_bahaya_atas\":" + String(suhuBahayaAtas, 1) + ",";
  json += "\"suhu_bahaya_bawah\":" + String(suhuBahayaBawah, 1);
  json += "}";
  return json;
}

// Satu request PATCH multi-path: status_terkini dan riwayat_data sekaligus
void kirimStatusGabungan(String waktu, String stPintu, String stMode, String stAlarm, bool simpanRiwayat) {
  String status = buatJsonStatus(waktu, stPintu, stMode, stAlarm);
  String payload = "{\"/tempe/status_terkini\":" + status;
  if (simpanRiwayat) {
    String key = waktu;
    key.replace(" ", "_");
    key.replace(":", "-");
    payload += ",\"/tempe/riwayat_data/" + key + "\":" + status;
  }
  payload += "}";
  kirimFirebase("/.json", "PATCH", payload);
}

// ---------------------- PENGECEKAN MEMORI ----------------------
void cekKesehatanMemori() {
  uint32_t blokTerbesar = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

  if (blokTerbesar < HEAP_BLOK_MINIMUM) {
    healthGagalBerturut++;
    Serial.println("[HEALTH] Blok memori kecil: " + String(blokTerbesar) + " (" + String(healthGagalBerturut) + "x)");
  } else {
    healthGagalBerturut = 0;
  }

  if (healthGagalBerturut >= HEALTH_MAX_GAGAL) {
    Serial.println("[HEALTH] Memori tidak pulih, restart otomatis");
    tulisKeSD("/LOG_KEJADIAN.CSV", ambilWaktuSekarang() + ",RESTART_MEMORI,Blok terbesar " + String(blokTerbesar));
    delay(100);
    ESP.restart();
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);
  Serial2.setTimeout(50);

  muatKonfigurasiNVS();

  pinMode(PIN_IR, INPUT);
  pinMode(PIN_RELAY, OUTPUT);
  pinMode(PIN_KIPAS, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(LED_AUTO, OUTPUT);
  pinMode(LED_ALARM, OUTPUT);
  pinMode(LED_MANUAL, OUTPUT);

  digitalWrite(PIN_RELAY, LOW);
  digitalWrite(PIN_KIPAS, LOW);
  digitalWrite(PIN_BUZZER, LOW);
  digitalWrite(LED_ALARM, LOW);

  katupServo.attach(PIN_SERVO);
  katupServo.write(SERVO_TUTUP);
  dht.begin();

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (SD.begin(SD_CS)) {
    sdTersedia = true;
    if (!SD.exists("/LOG_TELEMETRI.CSV")) {
      tulisKeSD("/LOG_TELEMETRI.CSV", "Waktu,Suhu_C,Kelembapan_Persen,Status_Pintu,Heater,Kipas,Servo_Derajat,Mode,Status_Alarm,Status_Internet");
    }
    if (!SD.exists("/LOG_KEJADIAN.CSV")) {
      tulisKeSD("/LOG_KEJADIAN.CSV", "Waktu,Jenis_Kejadian,Detail");
    }
  }

  tlsClient.setInsecure();
  httpClient.setReuse(true);

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");

  delay(200);
  pintuTerbukaSebelumnya = (digitalRead(PIN_IR) == HIGH);

  // Mode selalu AUTO saat boot. Alasan reset dicatat agar penyebab restart terlihat di log.
  catatKejadian("SISTEM_START", "Alat menyala | Alasan reset: " + teksAlasanReset());
}

void loop() {
  unsigned long sekarang = millis();

  // 1. Reconnect Wi-Fi
  if (WiFi.status() != WL_CONNECTED && (sekarang - waktuWifiTerakhir >= INTERVAL_WIFI_CEK_MS)) {
    waktuWifiTerakhir = sekarang;
    WiFi.reconnect();
  }

  // 2. UART dari ESP32-B
  prosesUartDariB();

  // 3. Perintah & konfigurasi dari web
  if (WiFi.status() == WL_CONNECTED) {
    if (sekarang - waktuCmdTerakhir >= INTERVAL_CMD_MS) {
      waktuCmdTerakhir = sekarang;
      cekPerintahDariWeb();
    }
    if (sekarang - waktuCfgTerakhir >= INTERVAL_CFG_MS) {
      waktuCfgTerakhir = sekarang;
      cekKonfigurasiDariWeb();
    }
  }

  // 4. Sensor IR pintu
  pintuTerbuka = (digitalRead(PIN_IR) == HIGH);
  if (pintuTerbuka && !pintuTerbukaSebelumnya) {
    if (!modeManual) {
      alarmPintuPaksa = true;
      alarmDibungkam = false;
      waktuBuzzerPintu = sekarang;
      perluSyncCepat = true;
      catatKejadian("PINTU_DIBUKA_PAKSA", "Pintu dibuka tanpa izin saat mode AUTO!");
    } else {
      perluSyncCepat = true;
      catatKejadian("PINTU_DIBUKA_SAH", "Pintu dibuka operator (Mode MANUAL)");
    }
  } else if (!pintuTerbuka && pintuTerbukaSebelumnya) {
    perluSyncCepat = true;
    catatKejadian("PINTU_DITUTUP", "Pintu chamber kembali tertutup rapat");
  }
  pintuTerbukaSebelumnya = pintuTerbuka;

  // 5. DHT22 (tiap 2 detik)
  if (sekarang - waktuDhtTerakhir >= INTERVAL_DHT_MS) {
    waktuDhtTerakhir = sekarang;
    float tBaca = dht.readTemperature();
    float hBaca = dht.readHumidity();
    if (!isnan(tBaca) && !isnan(hBaca)) {
      suhu = tBaca;
      kelembapan = hBaca;
      sensorDhtOk = true;
    }
  }

  // 6. Kontrol otomatis vs manual
  if (!modeManual) {
    if (sensorDhtOk) {
      if (suhu < suhuMin) statusHeater = true;
      else if (suhu >= suhuTargetOff) statusHeater = false;

      if (suhu > suhuBuangPanas) {
        statusKipas = true;
        sudutServo = SERVO_BUKA;
      } else {
        statusKipas = false;
        sudutServo = SERVO_TUTUP;
      }
    }
    alarmIklim = (sensorDhtOk && (suhu > suhuBahayaAtas || suhu < suhuBahayaBawah));
  } else {
    if (pintuTerbuka) waktuAktivitasManual = sekarang;
    if (!pintuTerbuka && (sekarang - waktuAktivitasManual >= TIMEOUT_MANUAL_MS)) {
      masukModeAuto("Timeout idle 10 menit");
    }
  }

  terapkanAktuator();

  // 7. Status ke LCD ESP32-B
  if (sekarang - waktuKirimLcd >= INTERVAL_LCD_MS) {
    waktuKirimLcd = sekarang;
    String pkt = "DATA|" + String(suhu, 1) + "|" + String(kelembapan, 0) + "|";
    pkt += (pintuTerbuka ? "BUKA" : "TUTUP") + String("|");
    pkt += (statusHeater ? "1" : "0") + String("|");
    pkt += (statusKipas ? "1" : "0") + String("|");
    pkt += String(sudutServo) + "|";
    pkt += (modeManual ? "MANUAL" : "AUTO") + String("|");
    pkt += (alarmPintuPaksa ? "PAKSA" : (alarmIklim ? "IKLIM" : "AMAN")) + String("|");
    pkt += (WiFi.status() == WL_CONNECTED ? "ON" : "OFF");
    Serial2.println(pkt);
  }

  // 8. Simpan & kirim telemetri
  bool waktunyaLogRutin  = (sekarang - waktuLogTerakhir >= INTERVAL_LOG_MS);
  bool waktunyaSyncCepat = perluSyncCepat && (sekarang - waktuSyncTerakhir >= INTERVAL_SYNC_MIN_MS);
  if (waktunyaLogRutin || waktunyaSyncCepat) {
    if (waktunyaLogRutin) waktuLogTerakhir = sekarang;
    waktuSyncTerakhir = sekarang;
    perluSyncCepat = false;
    bool simpanRiwayat = waktunyaLogRutin;

    String waktu   = ambilWaktuSekarang();
    String stPintu = pintuTerbuka ? "TERBUKA" : "TERTUTUP";
    String stMode  = modeManual ? "MANUAL" : "AUTO";
    String stAlarm = modeManual ? (manualBuzzer ? "MANUAL_ON" : "AMAN") :
                     (alarmPintuPaksa ? "PINTU_PAKSA" : (alarmIklim ? "SUHU_KRITIS" : "AMAN"));

    if (simpanRiwayat) {
      String stNet = (WiFi.status() == WL_CONNECTED) ? "ONLINE" : "OFFLINE";
      String barisCSV = waktu + "," + String(suhu, 1) + "," + String(kelembapan, 1) + "," +
                        stPintu + "," + (statusHeater ? "ON" : "OFF") + "," +
                        (statusKipas ? "ON" : "OFF") + "," + String(sudutServo) + "," +
                        stMode + "," + stAlarm + "," + stNet;
      tulisKeSD("/LOG_TELEMETRI.CSV", barisCSV);
    }

    if (WiFi.status() == WL_CONNECTED) {
      kirimStatusGabungan(waktu, stPintu, stMode, stAlarm, simpanRiwayat);
    }
  }

  // 9. Pemeriksaan memori berkala
  if (sekarang - waktuHealthTerakhir >= INTERVAL_HEALTH_MS) {
    waktuHealthTerakhir = sekarang;
    cekKesehatanMemori();
  }
}