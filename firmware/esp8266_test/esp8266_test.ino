/*
 * GENEL SİSTEM TESTİ — ESP8266 (NodeMCU / Wemos D1 mini / genel 4MB kart)
 *
 * Ana sketch (esp8266_node) ile AYNI EEPROM ayarlarını (Cfg, magic 0x49304432) ve AYNI Firebase
 * sabitlerini kullanır: aynı cihaza önce ana firmware ile ayar girdiysen burada tekrar girmen gerekmez.
 * Ayar yoksa ana sketch'teki gibi Seri ayar moduna düşer (ssid= pass= id= dpass= show save exit).
 * Koda HİÇBİR şifre gömülü değil (repo public).
 *
 * Açılışta 10 testi sırayla çalıştırır; her biri [PASS] / [FAIL] / [WARN] / [SKIP] basar, sonda özet tablo.
 * Seri Monitör: 115200 baud, satır sonu = "Newline". Komutlar: r = testleri tekrarla, c = ayar modu, h = yardım.
 * Periyodik döngü YOK: tek seferlik + 'r' ile tekrar.
 *
 * Testler: 1 Ayarlar, 2 WiFi, 3 NTP, 4 Sistem/flash/OTA yeri, 5 DHT22, 6 TLS+Firebase Auth (+tanı),
 *          7 Firestore yaz/oku/sil (cihazlar/<id>/test/ping), 8 Güvenlik negatif testi, 9 GitHub OTA json, 10 LED/ADC.
 * Ana cihaz dokümanlarına (cihazlar/<id>, canli, gecmis) YAZMAZ. Güncelleme/indirme YAPMAZ.
 *
 * Kart: NodeMCU 1.0 (ESP-12E) ; Flash Size: 4MB (FS:2MB OTA:~1019KB)
 * Kütüphaneler: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor"
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <time.h>
#include <DHT.h>
#include "google_root.h"

// ======================= AYARLAR (ana sketch ile AYNI, gizli olmayan) =======================
#define FB_PROJECT       "dashboardveritabani"
#define FB_API_KEY       "AIzaSyAaSlbKLJxQIqGzaUXsIt8RwGM8XM9fg7w"   // Firebase web anahtarı gizli değildir; koruma kurallarda + Auth'ta
#define DEVICE_DOMAIN    "cihaz.example.com"
#define OTA_JSON_URL     "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/esp8266.json"
#define OTA_URL_PREFIX   "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/"
#define VERIFY_TLS       1               // Google'a sertifika doğrulamalı bağlan (ana sketch ile aynı)
#define DHT_PIN          4               // NodeMCU/D1 mini: D2 = GPIO4
#define DHT_TYPE         DHT22
#define BOARD_NAME       "ESP8266 NodeMCU"
#define TEST_COUNT       10
// ===========================================================================================

// ---------- Cihazın flash'ında saklanan ayarlar (ana sketch ile BİREBİR aynı yapı) ----------
struct Cfg {
  uint32_t magic;
  char ssid[33];
  char pass[64];
  char id[24];
  char dpass[48];
};
const uint32_t CFG_MAGIC = 0x49304432;
Cfg cfg;

DHT dht(DHT_PIN, DHT_TYPE);
BearSSL::X509List gRoots;

String idToken;
unsigned long tokenAt = 0;
const unsigned long TOKEN_LIFE_MS = 50UL * 60 * 1000;
bool tlsInsecure = false;    // doğrulamalı TLS başarısız ama doğrulamasız çalıştıysa true (sonraki testler devam edebilsin)
bool fsQuiet = false;        // negatif testte "403" uyarısını bastırır

// ---------- Test sonuçları ----------
enum { R_NONE = 0, R_PASS, R_WARN, R_FAIL, R_SKIP };
struct Res { uint8_t st; char reason[120]; };
Res res[TEST_COUNT + 1];
const char* const TNAME[TEST_COUNT + 1] = {
  "", "Ayarlar (EEPROM)", "WiFi", "NTP saat", "Sistem bilgisi", "DHT22 sensör",
  "TLS + Firebase Auth", "Firestore yaz/oku/sil", "Güvenlik negatif testi", "GitHub OTA erişimi", "LED / ADC"
};

const char* stName(uint8_t s) {
  switch (s) { case R_PASS: return "PASS"; case R_WARN: return "WARN"; case R_FAIL: return "FAIL"; case R_SKIP: return "SKIP"; }
  return "????";
}

void hdr(int n) {
  Serial.printf("\n--- Test %d/%d: %s ---\n", n, TEST_COUNT, TNAME[n]);
}

void rec(int n, uint8_t st, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(res[n].reason, sizeof res[n].reason, fmt, ap);
  va_end(ap);
  res[n].st = st;
  Serial.printf("[%s] Test %d - %s: %s\n", stName(st), n, TNAME[n], res[n].reason);
}

// ---------- Ayarlar (EEPROM) — ana sketch ile aynı ----------
bool loadCfg() {
  EEPROM.begin(sizeof(Cfg));
  EEPROM.get(0, cfg);
  cfg.ssid[sizeof cfg.ssid - 1] = 0;  cfg.pass[sizeof cfg.pass - 1] = 0;
  cfg.id[sizeof cfg.id - 1] = 0;      cfg.dpass[sizeof cfg.dpass - 1] = 0;
  return cfg.magic == CFG_MAGIC && cfg.ssid[0] && cfg.id[0] && cfg.dpass[0];
}

void saveCfg() {
  cfg.magic = CFG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

bool validId(const String& v) {
  if (v.length() < 3 || v.length() >= sizeof cfg.id) return false;
  for (unsigned i = 0; i < v.length(); i++) {
    char c = v[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}
bool validJsonSafe(const String& v, size_t maxLen) {
  if (v.length() < 6 || v.length() >= maxLen) return false;
  for (unsigned i = 0; i < v.length(); i++) {
    char c = v[i];
    if (c == '"' || c == '\\' || c < 32) return false;
  }
  return true;
}

void handleCmd(String line) {
  line.trim();
  if (line.length() == 0) return;
  if (line.startsWith("ssid=")) {
    String v = line.substring(5);
    if (v.length() == 0 || v.length() >= sizeof cfg.ssid) { Serial.println("HATA: ssid 1-32 karakter"); return; }
    strlcpy(cfg.ssid, v.c_str(), sizeof cfg.ssid); Serial.println("ok");
  } else if (line.startsWith("pass=")) {
    String v = line.substring(5);
    if (v.length() >= sizeof cfg.pass) { Serial.println("HATA: pass en fazla 63 karakter"); return; }
    strlcpy(cfg.pass, v.c_str(), sizeof cfg.pass); Serial.println("ok");
  } else if (line.startsWith("id=")) {
    String v = line.substring(3);
    if (!validId(v)) { Serial.println("HATA: id 3-23 karakter, sadece a-z 0-9 -"); return; }
    strlcpy(cfg.id, v.c_str(), sizeof cfg.id); Serial.println("ok");
  } else if (line.startsWith("dpass=")) {
    String v = line.substring(6);
    if (!validJsonSafe(v, sizeof cfg.dpass)) { Serial.println("HATA: dpass 6-47 karakter, \" ve \\ olmasın"); return; }
    strlcpy(cfg.dpass, v.c_str(), sizeof cfg.dpass); Serial.println("ok");
  } else if (line == "show") {
    Serial.printf("ssid=%s\npass=(%u karakter)\nid=%s\ndpass=(%u karakter)\n",
                  cfg.ssid, (unsigned)strlen(cfg.pass), cfg.id, (unsigned)strlen(cfg.dpass));
  } else if (line == "save") {
    if (!cfg.ssid[0] || !cfg.id[0] || !cfg.dpass[0]) { Serial.println("HATA: ssid, id, dpass dolu olmalı"); return; }
    saveCfg();
    Serial.println("Kaydedildi, yeniden başlıyor...");
    delay(300);
    ESP.restart();
  } else if (line == "exit") {
    ESP.restart();
  } else {
    Serial.println("Bilinmeyen komut. ssid= pass= id= dpass= show save exit");
  }
}

// firstTime=true: ayar yok, boş başla. false: mevcut ayarlar üzerinden düzenle. Geri dönmez (save/exit -> yeniden başlat).
void configMode(bool firstTime) {
  if (firstTime) memset(&cfg, 0, sizeof cfg);
  Serial.println();
  Serial.println(F("=== AYAR MODU ==="));
  Serial.println(F("Komutlar: ssid=...  pass=...  id=...  dpass=...  show  save  exit"));
  String line;
  unsigned long lastHint = 0;
  for (;;) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\r') continue;
      if (c == '\n') { handleCmd(line); line = ""; }
      else if (line.length() < 120) line += c;
    }
    if (firstTime && millis() - lastHint > 10000) {
      lastHint = millis();
      Serial.println(F("(Ayar yok. ssid= pass= id= dpass= yazıp save de. Seri Monitör: Newline)"));
    }
    delay(5);
  }
}

// ---------- Yardımcılar ----------
bool timeValid() { return time(nullptr) > 1700000000; }

String jsonStr(const String& j, const char* key) {
  String k = String("\"") + key + "\"";
  int i = j.indexOf(k);            if (i < 0) return "";
  i = j.indexOf(':', i + k.length()); if (i < 0) return "";
  int a = j.indexOf('"', i + 1);   if (a < 0) return "";
  int b = j.indexOf('"', a + 1);   if (b < 0) return "";
  return j.substring(a + 1, b);
}

void tlsSetup(BearSSL::WiFiClientSecure& c, bool insecure) {
  if (insecure || !VERIFY_TLS) {
    c.setInsecure();
  } else {
    c.setTrustAnchors(&gRoots);
    c.setX509Time(time(nullptr));
  }
}

// UTF-8 farkında sütun hizalama
void printPadded(const char* s, int width) {
  Serial.print(s);
  int n = 0;
  for (const char* p = s; *p; p++) if (((uint8_t)*p & 0xC0) != 0x80) n++;
  for (int i = n; i < width; i++) Serial.print(' ');
}

// ---------- Firebase Auth ----------
// Dönüş: HTTP kodu (<=0 bağlantı/TLS hatası). resp: gövde, sslErr: TLS hata metni.
int signInRaw(bool insecure, String& resp, char* sslErr, size_t n) {
  sslErr[0] = 0;
  resp = "";
  BearSSL::WiFiClientSecure client;
  tlsSetup(client, insecure);
  HTTPClient http;
  if (!http.begin(client, "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" FB_API_KEY)) return -1;
  http.useHTTP10(true);
  http.setTimeout(12000);
  http.addHeader("Content-Type", "application/json");
  String body = String("{\"email\":\"") + cfg.id + "@" DEVICE_DOMAIN "\",\"password\":\"" + cfg.dpass + "\",\"returnSecureToken\":true}";
  int code = http.POST(body);
  if (code > 0) resp = http.getString();
  else client.getLastSSLError(sslErr, n);
  http.end();
  return code;
}

bool ensureToken() {
  if (idToken.length() > 0 && millis() - tokenAt < TOKEN_LIFE_MS) return true;
  idToken = "";
  String resp; char eb[96];
  int code = signInRaw(tlsInsecure, resp, eb, sizeof eb);
  if (code != 200) return false;
  idToken = jsonStr(resp, "idToken");
  tokenAt = millis();
  return idToken.length() > 100;
}

// ---------- Firestore REST ----------
// Dönüş: HTTP kodu (<=0 = bağlantı hatası, -100 = giriş yapılamadı)
int fsRequest(const char* method, const String& path, const String& body, String* out = nullptr) {
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!ensureToken()) return -100;
    BearSSL::WiFiClientSecure client;
    tlsSetup(client, tlsInsecure);
    HTTPClient http;
    String url = String("https://firestore.googleapis.com/v1/projects/") + FB_PROJECT +
                 "/databases/(default)/documents/" + path;
    if (!http.begin(client, url)) return -1;
    http.useHTTP10(true);
    http.setTimeout(10000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + idToken);
    int code = http.sendRequest(method, body);
    if (out && code > 0) *out = http.getString();
    if (code <= 0) {
      char eb[96] = "";
      client.getLastSSLError(eb, sizeof eb);
      Serial.printf("  [FS] bağlantı hatası %d ssl: %s\n", code, eb);
    }
    http.end();
    if (code == 401 && attempt == 0) { idToken = ""; continue; }
    if (code == 403 && !fsQuiet) Serial.println(F("  [FS] 403: Firestore kuralları bu hesabı reddetti (e-posta/id eşleşiyor mu?)"));
    return code;
  }
  return -1;
}

// Firebase hata mesajına göre kullanıcıya ne yapacağını söyler
const char* authHint(const String& m) {
  if (m.startsWith("EMAIL_NOT_FOUND"))
    return "Firebase Console > Authentication > Users > Add user: e-posta = <id>@cihaz.example.com ekle";
  if (m.startsWith("INVALID_LOGIN_CREDENTIALS") || m.startsWith("INVALID_PASSWORD"))
    return "Şifre yanlış (veya kullanıcı yok): 'c' ile dpass=... gir; Firebase'deki cihaz şifresiyle AYNI olmalı";
  if (m.startsWith("USER_DISABLED"))
    return "Kullanıcı devre dışı: Firebase Console > Authentication > Users'tan etkinleştir";
  if (m.startsWith("TOO_MANY_ATTEMPTS"))
    return "Çok fazla deneme: birkaç dakika bekleyip 'r' ile tekrar dene";
  if (m.startsWith("OPERATION_NOT_ALLOWED") || m.startsWith("PASSWORD_LOGIN_DISABLED"))
    return "Authentication > Sign-in method'da E-posta/Şifre sağlayıcısını etkinleştir";
  if (m.indexOf("API key") >= 0 || m.startsWith("API_KEY") || m.startsWith("INVALID_API_KEY"))
    return "FB_API_KEY geçersiz/kısıtlı: Firebase proje ayarlarından web API anahtarını kontrol et";
  if (m.startsWith("INVALID_EMAIL"))
    return "E-posta biçimi geçersiz: id sadece a-z 0-9 - olmalı";
  return "Beklenmeyen Firebase yanıtı: proje adı/API anahtarı/Authentication ayarlarını kontrol et";
}

// ======================= TESTLER =======================

// 1) Config
bool testConfig() {
  hdr(1);
  Serial.printf("  id=%s  ssid=%s  pass=%u karakter  dpass=%u karakter\n",
                cfg.id, cfg.ssid, (unsigned)strlen(cfg.pass), (unsigned)strlen(cfg.dpass));
  if (cfg.magic != CFG_MAGIC) { rec(1, R_FAIL, "EEPROM'da geçerli ayar yok (magic uyuşmuyor) -> 'c' ile ayar gir"); return false; }
  if (!cfg.ssid[0]) { rec(1, R_FAIL, "ssid boş -> 'c' ile ayar gir"); return false; }
  if (!cfg.id[0]) { rec(1, R_FAIL, "id boş -> 'c' ile ayar gir"); return false; }
  if (!validId(String(cfg.id))) { rec(1, R_FAIL, "id geçersiz (3-23 karakter, a-z 0-9 -) -> 'c' ile düzelt"); return false; }
  if (strlen(cfg.dpass) < 6) { rec(1, R_FAIL, "dpass boş/çok kısa -> 'c' ile ayar gir"); return false; }
  if (!cfg.pass[0]) {
    rec(1, R_WARN, "ayarlar tamam ama WiFi şifresi boş (açık ağ mı?); id uzunluk=%u dpass uzunluk=%u",
        (unsigned)strlen(cfg.id), (unsigned)strlen(cfg.dpass));
    return true;
  }
  rec(1, R_PASS, "id=%s, ssid dolu, wifi şifresi %u kr, dpass %u kr", cfg.id, (unsigned)strlen(cfg.pass), (unsigned)strlen(cfg.dpass));
  return true;
}

// 2) WiFi
bool testWifi() {
  hdr(2);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.hostname(cfg.id);
  WiFi.disconnect();
  delay(200);
  WiFi.begin(cfg.ssid, cfg.pass);
  Serial.print("  bağlanıyor");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 30000) {
    if (WiFi.status() == WL_WRONG_PASSWORD) break;
    delay(300); Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    switch (WiFi.status()) {
      case WL_NO_SSID_AVAIL:  rec(2, R_FAIL, "SSID '%s' bulunamadı (ad yanlış / menzil dışı / ağ 5GHz olabilir)", cfg.ssid); break;
      case WL_WRONG_PASSWORD:
      case WL_CONNECT_FAILED: rec(2, R_FAIL, "bağlantı reddedildi: WiFi şifresi yanlış olabilir ('c' ile pass= düzelt)"); break;
      default:                rec(2, R_FAIL, "30 sn içinde bağlanılamadı (durum=%d)", (int)WiFi.status()); break;
    }
    return false;
  }
  unsigned long dt = millis() - t0;
  int rssi = WiFi.RSSI();
  Serial.printf("  SSID=%s  RSSI=%d dBm  IP=%s  GW=%s  DNS=%s  (%lu ms)\n", WiFi.SSID().c_str(), rssi,
                WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                WiFi.dnsIP().toString().c_str(), dt);
  IPAddress ip;
  bool dnsOk = WiFi.hostByName("identitytoolkit.googleapis.com", ip);
  if (dnsOk) Serial.printf("  DNS çözümleme ok: %s\n", ip.toString().c_str());
  if (!dnsOk) { rec(2, R_WARN, "bağlandı (IP %s) ama DNS çözülemedi: internet yok / DNS bozuk", WiFi.localIP().toString().c_str()); return true; }
  if (rssi < -80) { rec(2, R_WARN, "bağlandı ama sinyal zayıf (%d dBm < -80): antene/modeme yaklaş", rssi); return true; }
  rec(2, R_PASS, "%s, %d dBm, IP %s", WiFi.SSID().c_str(), rssi, WiFi.localIP().toString().c_str());
  return true;
}

// 3) NTP
bool testNtp() {
  hdr(3);
  configTime(3 * 3600, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");  // TR = UTC+3
  unsigned long t0 = millis();
  while (!timeValid() && millis() - t0 < 20000) delay(250);
  if (!timeValid()) { rec(3, R_FAIL, "20 sn içinde saat alınamadı: UDP 123 engelli olabilir / internet yok"); return false; }
  time_t now = time(nullptr);
  struct tm tmv; localtime_r(&now, &tmv);
  char buf[32];
  strftime(buf, sizeof buf, "%d.%m.%Y %H:%M:%S", &tmv);
  rec(3, R_PASS, "yerel saat (UTC+3): %s  (%lu ms)", buf, millis() - t0);
  return true;
}

// 4) Sistem bilgisi
void testSystem() {
  hdr(4);
  uint32_t real = ESP.getFlashChipRealSize(), conf = ESP.getFlashChipSize();
  uint32_t sk = ESP.getSketchSize(), fr = ESP.getFreeSketchSpace();
  uint32_t heap = ESP.getFreeHeap(), mb = ESP.getMaxFreeBlockSize();
  Serial.printf("  serbest heap=%u B  en büyük blok=%u B  parçalanma=%u%%\n", heap, mb, ESP.getHeapFragmentation());
  Serial.printf("  flash: gerçek=%u KB  derleme ayarı=%u KB  chip id=%06X\n", real / 1024, conf / 1024, ESP.getFlashChipId());
  Serial.printf("  sketch boyutu=%u B  OTA için boş alan=%u B  (CPU %u MHz)\n", sk, fr, ESP.getCpuFreqMHz());

  uint8_t st = R_PASS;
  char why[112]; why[0] = 0;
  auto up = [&](uint8_t s, const char* m) { if (s > st) { st = s; strlcpy(why, m, sizeof why); } };

  if (conf > real) {   // ayar çipten büyük: EEPROM/OTA adresleri çip dışına taşar, ayarlar güvenilmez
    char m[112];
    snprintf(m, sizeof m, "Flash Size ayarı gerçekten BÜYÜK (ayar %u KB, gerçek %u KB): ayarı düşür", conf / 1024, real / 1024);
    up(R_FAIL, m);
  }
  if (real <= 512 * 1024) up(R_WARN, "512KB flash: internet OTA DESTEKLENMEZ, sadece kabloyla yüklenir");
  else if (fr < sk) up(R_FAIL, "OTA için yer yok (boş alan < sketch): internet OTA çalışmaz, Flash Size/bölümü kontrol et");
  if (real > conf) {
    char m[112];
    snprintf(m, sizeof m, "Flash Size ayarı gerçekten küçük: gerçek %u KB, ayar %u KB", real / 1024, conf / 1024);
    up(R_WARN, m);
  }
  if (heap < 12000) up(R_WARN, "serbest heap düşük (<12KB): TLS bağlantıları sorun çıkarabilir");

  if (st == R_PASS)
    rec(4, R_PASS, "heap %u B, flash %u KB doğru, sketch %u B, OTA boş alan %u B", heap, real / 1024, sk, fr);
  else
    rec(4, st, "%s (heap %u B, sketch %u B, OTA alan %u B)", why, heap, sk, fr);
}

// 5) DHT22
void testDht() {
  hdr(5);
  dht.begin();
  float t = NAN, h = NAN;
  int tries = 0;
  for (int i = 1; i <= 3; i++) {
    tries = i;
    delay(2000);                       // DHT22 en az 2 sn aralık ister
    t = dht.readTemperature();
    h = dht.readHumidity();
    Serial.printf("  deneme %d/3: t=%.1f  h=%.1f\n", i, t, h);
    if (!isnan(t) && !isnan(h)) break;
  }
  if (isnan(t) || isnan(h)) {
    Serial.printf("  İPUCU: DATA kablosu GPIO%d'ye bağlı mı? DATA ile 3.3V arasında 10k pull-up var mı? VCC 3.3V mu? DHT_TYPE doğru mu (DHT22/DHT11)?\n", DHT_PIN);
    rec(5, R_FAIL, "3 denemede de NaN: kablo / 10k pull-up / pin (GPIO%d) kontrol et", DHT_PIN);
    return;
  }
  if (t < -40 || t > 80 || h < 0 || h > 100) {
    rec(5, R_FAIL, "mantıksız değer: t=%.1f C (-40..80), nem=%.1f %% (0..100) -> sensör/kablo/DHT_TYPE", t, h);
    return;
  }
  rec(5, R_PASS, "sıcaklık=%.1f C, nem=%.1f %% (%d. denemede)", t, h, tries);
}

// 6) TLS + Firebase Auth (+ tanı)
bool testAuth() {
  hdr(6);
  idToken = ""; tlsInsecure = false;
  if (!timeValid()) Serial.println(F("  NOT: saat geçersiz (NTP başarısız); doğrulamalı TLS bu yüzden başarısız olabilir."));
#if !VERIFY_TLS
  Serial.println(F("  NOT: VERIFY_TLS=0, doğrulama zaten kapalı."));
#endif
  String r1, r2; char e1[96], e2[96];
  int c1 = signInRaw(false, r1, e1, sizeof e1);
  if (c1 == 200) {
    idToken = jsonStr(r1, "idToken");
    tokenAt = millis();
    if (idToken.length() > 100) {
      rec(6, R_PASS, "TLS (GTS Root R1 doğrulamalı) + giriş ok, token %u kr", (unsigned)idToken.length());
      return true;
    }
    idToken = "";
    rec(6, R_FAIL, "HTTP 200 ama idToken yok/kısa: beklenmeyen yanıt");
    return false;
  }

  if (c1 <= 0) Serial.printf("  doğrulamalı istek: bağlantı/TLS hatası %d  ssl: %s\n", c1, e1);
  else Serial.printf("  doğrulamalı istek: HTTP %d  mesaj: %s\n", c1, jsonStr(r1, "message").c_str());

  if (c1 > 0) {   // sunucu cevap verdi, TLS sorunu yok: şifreyi tekrar göndermeden sonucu yorumla
    String m1 = jsonStr(r1, "message");
    Serial.printf("  NE YAPMALI: %s\n", authHint(m1));
    rec(6, R_FAIL, "HTTP %d %s -> %s", c1, m1.c_str(), authHint(m1));
    return false;
  }
  Serial.println(F("  TANI: TLS kurulamadı; aynı istek doğrulamasız (setInsecure) deneniyor (şifre doğrulanmamış kanaldan gider!)..."));
  int c2 = signInRaw(true, r2, e2, sizeof e2);
  if (c2 <= 0) Serial.printf("  doğrulamasız istek: bağlantı hatası %d  ssl: %s\n", c2, e2);
  else Serial.printf("  doğrulamasız istek: HTTP %d  mesaj: %s\n", c2, jsonStr(r2, "message").c_str());

  if (c2 == 200) {
    idToken = jsonStr(r2, "idToken");
    tokenAt = millis();
    tlsInsecure = true;
    Serial.println(F("  Sonraki testler doğrulamasız TLS ile devam edecek."));
    rec(6, R_FAIL, "TLS doğrulama sorunu (saat/kök sertifika): doğrulamasız giriş çalışıyor, doğrulamalı çalışmıyor");
    return true;
  }
  if (c2 > 0) {
    String m = jsonStr(r2, "message");
    Serial.printf("  NE YAPMALI: %s\n", authHint(m));
    if (c1 <= 0) rec(6, R_FAIL, "TLS doğrulama sorunu (saat/kök sertifika) VE HTTP %d %s", c2, m.c_str());
    else rec(6, R_FAIL, "HTTP %d %s -> %s", c2, m.c_str(), authHint(m));
    return false;
  }
  Serial.println(F("  NE YAPMALI: internet/DNS erişimini ve saati kontrol et; identitytoolkit.googleapis.com:443 engelli olabilir."));
  rec(6, R_FAIL, "sunucuya ulaşılamıyor (doğrulamalı=%d, doğrulamasız=%d)", c1, c2);
  return false;
}

// 7) Firestore yaz/oku/sil (sadece cihazlar/{id}/test/ping)
void testFirestore() {
  hdr(7);
  String val = String(millis()) + "-" + String(ESP.random() % 1000000UL);
  String path = String("cihazlar/") + cfg.id + "/test/ping";
  Serial.printf("  değer=%s\n  yol=%s\n", val.c_str(), path.c_str());

  int cw = fsRequest("PATCH", path, String("{\"fields\":{\"deger\":{\"stringValue\":\"") + val + "\"}}}");
  Serial.printf("  yaz (PATCH)  -> %d\n", cw);
  if (cw != 200) {
    if (cw == 403) rec(7, R_FAIL, "yazma HTTP 403: firestore.rules cihazlar/%s/** için yayınlandı mı? id e-postayla eşleşiyor mu?", cfg.id);
    else rec(7, R_FAIL, "yazma başarısız (HTTP %d)", cw);
    return;
  }
  String got;
  int cr = fsRequest("GET", path, "", &got);
  Serial.printf("  oku (GET)    -> %d\n", cr);
  bool match = (cr == 200) && got.indexOf(val) >= 0;
  int cd = fsRequest("DELETE", path, "");
  Serial.printf("  sil (DELETE) -> %d\n", cd);

  if (cr != 200) { rec(7, R_FAIL, "okuma başarısız (HTTP %d)", cr); return; }
  if (!match)    { rec(7, R_FAIL, "okunan değer yazılanla eşleşmedi"); return; }
  if (cd != 200) { rec(7, R_WARN, "yaz/oku ok, ama test dokümanı silinemedi (HTTP %d)", cd); return; }
  rec(7, R_PASS, "yaz=%d oku=%d eşleşti sil=%d", cw, cr, cd);
}

// 8) Güvenlik negatif testi
void testSecurity() {
  hdr(8);
  // Kimlik "__x__" biçiminde OLAMAZ (Firestore ayrılmış kimlik: 400 döner, kurala hiç varmaz).
  const char* otherId = "zz-yetkisiz-test";
  if (strcmp(cfg.id, otherId) == 0) { rec(8, R_SKIP, "cihaz id'si test kimliğiyle aynı"); return; }
  // Kurallar her şeyi reddediyorsa test 7 de 403 alır ve bu testin 403'ü anlamsız olur (yanlış-pozitif).
  if (res[7].st != R_PASS && res[7].st != R_WARN) { rec(8, R_SKIP, "önce test 7 (kendi dokümanına erişim) geçmeli"); return; }
  fsQuiet = true;
  String body;
  int code = fsRequest("GET", String("cihazlar/") + otherId, "", &body);
  fsQuiet = false;
  Serial.printf("  başka cihaz dokümanı okuma (GET cihazlar/%s) -> %d\n", otherId, code);
  if (code == 403 && body.indexOf("PERMISSION_DENIED") < 0) {
    rec(8, R_WARN, "HTTP 403 ama PERMISSION_DENIED değil (API kapalı olabilir): kural sonucu doğrulanamadı");
  } else if (code == 403) {
    rec(8, R_PASS, "HTTP 403 PERMISSION_DENIED: kurallar doğru çalışıyor (başka cihaza erişim reddedildi)");
  } else if (code == 404) {
    Serial.println(F("  AÇIKLAMA: Kural reddetseydi 403 gelirdi. 404, kuralın okumaya İZİN verdiği ama dokümanın olmadığı anlamına gelir."));
    rec(8, R_WARN, "HTTP 404: okuma izni verilmiş (doküman yok) - kurallar fazla açık olabilir");
  } else if (code == 200) {
    rec(8, R_FAIL, "HTTP 200: başka cihaz dokümanı okundu - kurallar fazla açık, firestore.rules'u kontrol et");
  } else {
    rec(8, R_WARN, "beklenmeyen HTTP %d: sonuç yorumlanamadı", code);
  }
}

// 9) GitHub OTA erişimi (sadece json oku, indirme/güncelleme YOK)
void testGithub() {
  hdr(9);
  String json;
  int code;
  {
    BearSSL::WiFiClientSecure client;
    client.setInsecure();           // ana sketch ile aynı
    HTTPClient http;
    if (!http.begin(client, String(OTA_JSON_URL) + "?t=" + millis())) { rec(9, R_FAIL, "http.begin başarısız"); return; }
    http.useHTTP10(true);
    http.setTimeout(10000);
    code = http.GET();
    if (code == 200) json = http.getString();
    http.end();
  }
  Serial.printf("  GET %s -> %d\n", OTA_JSON_URL, code);
  if (code != 200) {
    if (code == 404) rec(9, R_FAIL, "HTTP 404: json yok/yanlış yol (repo public mi? dosya main dalında mı?)");
    else rec(9, R_FAIL, "json alınamadı (HTTP %d)", code);
    return;
  }
  int vi = json.indexOf("\"version\"");
  int ui = json.indexOf("\"url\"");
  if (vi < 0 || ui < 0) { rec(9, R_FAIL, "json bozuk (version/url alanı yok)"); return; }
  int ver = json.substring(json.indexOf(':', vi) + 1).toInt();
  String url = jsonStr(json, "url");
  Serial.printf("  sürüm=%d\n  url=%s\n", ver, url.c_str());
  if (url.length() == 0) { rec(9, R_FAIL, "url alanı boş/okunamadı"); return; }
  if (!url.startsWith(OTA_URL_PREFIX)) { rec(9, R_WARN, "sürüm=%d ama url ana sketch'in izin verdiği adresle başlamıyor", ver); return; }
  rec(9, R_PASS, "uzak sürüm=%d, url izinli adreste (indirme yapılmadı)", ver);
}

// 10) LED + A0 (sadece NodeMCU)
void testLedAdc() {
  hdr(10);
  pinMode(LED_BUILTIN, OUTPUT);
  for (int i = 0; i < 3; i++) {            // görsel test: yerleşik LED (aktif-LOW) 3 kez yanıp söner
    digitalWrite(LED_BUILTIN, LOW);  delay(200);
    digitalWrite(LED_BUILTIN, HIGH); delay(200);
  }
  int raw = analogRead(A0);
  Serial.printf("  A0 ham değer=%d (0-1023; boş pin rastgele okunabilir)\n", raw);
  rec(10, R_PASS, "LED 3 kez yanıp söndü (gözle doğrula); A0 ham=%d", raw);
}

// ---------- Özet ----------
void summary() {
  int cnt[5] = {0, 0, 0, 0, 0};
  Serial.println(F("\n================ ÖZET ================"));
  for (int i = 1; i <= TEST_COUNT; i++) {
    cnt[res[i].st]++;
    Serial.printf(" %2d. ", i);
    printPadded(TNAME[i], 26);
    Serial.printf("[%s] %s\n", stName(res[i].st), res[i].reason);
  }
  int ran = TEST_COUNT - cnt[R_SKIP];
  Serial.println(F("--------------------------------------"));
  Serial.printf(" Skor: %d/%d PASS  |  %d WARN  |  %d FAIL  |  %d SKIP\n", cnt[R_PASS], ran, cnt[R_WARN], cnt[R_FAIL], cnt[R_SKIP]);
  if (cnt[R_FAIL] > 0) Serial.println(F(" SONUÇ: SORUN VAR - FAIL satırlarındaki önerilere bak"));
  else if (cnt[R_WARN] > 0) Serial.println(F(" SONUÇ: Çalışıyor ama uyarılar var"));
  else Serial.println(F(" SONUÇ: TÜM TESTLER GEÇTİ"));
  Serial.println(F("======================================"));
  Serial.println(F("Komutlar: r = testleri tekrarla | c = ayar modu | h = yardım   (Seri Monitör: Newline)"));
}

void runTests() {
  for (int i = 0; i <= TEST_COUNT; i++) { res[i].st = R_NONE; res[i].reason[0] = 0; }
  Serial.printf("\n\n##### GENEL SİSTEM TESTİ - %s #####\n", BOARD_NAME);
  Serial.printf("SDK %s, çekirdek %s\n", ESP.getSdkVersion(), ESP.getCoreVersion().c_str());

  bool cfgOk = testConfig();
  bool wifiOk = false, timeOk = false, authOk = false;

  if (cfgOk) wifiOk = testWifi();
  else { hdr(2); rec(2, R_SKIP, "ayarlar geçersiz"); }

  if (wifiOk) timeOk = testNtp();
  else { hdr(3); rec(3, R_SKIP, "WiFi yok"); }

  testSystem();
  testDht();

  if (wifiOk) authOk = testAuth();
  else { hdr(6); rec(6, R_SKIP, "WiFi yok"); }

  if (authOk) {
    testFirestore();
    testSecurity();
  } else {
    hdr(7); rec(7, R_SKIP, "Auth başarısız/atlandı");
    hdr(8); rec(8, R_SKIP, "Auth başarısız/atlandı");
  }

  if (wifiOk) testGithub();
  else { hdr(9); rec(9, R_SKIP, "WiFi yok"); }

  testLedAdc();
  (void)timeOk;
  summary();
  while (Serial.available()) Serial.read();
}

void printHelp() {
  Serial.println(F("\nKomutlar (yazıp Enter):"));
  Serial.println(F("  r = tüm testleri tekrar çalıştır"));
  Serial.println(F("  c = ayar moduna gir (ssid= pass= id= dpass= show save exit)"));
  Serial.println(F("  h = bu yardım"));
}

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.printf("== Genel sistem testi (%s) ==\n", BOARD_NAME);
  gRoots.append(GTS_ROOT_R1);
  if (!loadCfg()) configMode(true);   // hiç ayar yoksa dönmez
  runTests();                          // tek seferlik; tekrar için 'r'
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line.trim(); line.toLowerCase();
      if (line == "r") { if (!loadCfg()) configMode(true); runTests(); }
      else if (line == "c") { configMode(false); }
      else if (line == "h" || line == "?") printHelp();
      else if (line.length()) Serial.println(F("Bilinmeyen komut. r / c / h"));
      line = "";
    } else if (line.length() < 40) line += c;
  }
  delay(10);
}
