/*
 * PORTAKAL - NodeMCU (ESP8266) ev hava istasyonu + gaz alarmi
 *
 * Yaptiklari:
 *   - DHT11 sicaklik/nem, MQ gaz alarmi (isinma + debounce), 16x2 I2C LCD (saat, tarih, T/H, durum)
 *   - Pot ile LED serit parlakligi (D7 -> MOSFET modulu, 1 kHz PWM, gamma), gazda LED yanip soner
 *   - Pasif buzzer alarmi (non-blocking)
 *   - WiFi (non-blocking, ustel geri cekilmeli yeniden baglanma) + NTP saat (TR = UTC+3)
 *   - Doğrudan Cloudflare Worker'a (POST /api/veri) veri yollar (ESP-01 devreden cikarildi)
 *   - INTERNETTEN KENDINI GUNCELLER (OTA): GitHub'daki json'da yeni surum varsa .bin'i indirir
 *   - WiFi ve Worker bilgileri KODDA DEGIL, cihazin flash'inda (repo public!). Seri'den girilir.
 *   - WiFi/Worker yokken de gaz alarmi yerel olarak (ekran + buzzer + LED) calisir.
 *
 * Arduino IDE:
 *   Kart  : "NodeMCU 1.0 (ESP-12E Module)"
 *   Flash : "4MB (FS:2MB OTA:~1019KB)"   <- internet OTA icin sart
 *   Kutuphaneler: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor",
 *                 "LiquidCrystal I2C" (Frank de Brabander). Baska kutuphane gerekmez.
 *
 * Seri Monitor (115200, Newline) komutlari:
 *   yardim | durum | mac | ekran | yilbasi | ssid <ad> | sifre <sifre>
 *   worker <url> | anahtar <key> | cihaz <id> | gonder | kaydet | ota | gaztest | sifirla
 *   Ornek:  worker https://masa-modulu.xxx.workers.dev  ->  anahtar ...  ->  cihaz nodemcu-1  ->  kaydet
 *
 * Pinler: D5 DHT11 | D0 MQ DO | D6 buzzer | D7 MOSFET PWM | A0 pot | D1 SCL | D2 SDA
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266httpUpdate.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <time.h>

// ======================= AYARLAR =======================
#ifndef FW_VERSION
#define FW_VERSION      1     // GitHub Actions derlerken -DFW_VERSION=<kosu no> verir; elle derlersen burayi artir
#endif
#define DEBUG           1     // 0 = seri ayrintilari kapali
#define OTA_JSON_URL    "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/portakal_nodemcu.json"
#define OTA_URL_ONEKI   "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/"
#define AUTO_OTA        1     // 0 = sadece `ota` komutuyla

#define DHT_PIN    D5
#define DHT_TYPE   DHT11
#define MQ_PIN     D0
#define BUZZER_PIN D6
#define LED_PIN    D7
#define POT_PIN    A0
#define SDA_PIN    D2
#define SCL_PIN    D1

#define DHT_SURE          2000UL
#define MQ_SURE           250UL
#define MQ_ISINMA         30000UL     // acilistan sonra ilk 30 sn gaz alarmi yok sayilir
#define BUZ_SURE          700UL
#define POT_SURE          25UL
#define LCD_KONTROL_SURE  5000UL
#define LCD_REINIT_SURE   600000UL     // 10 dk (sadece sigorta; ekran bozulmadikca yeniden baslatma gorunur titreme yapar)
#define GECE_BASLA        2     // gece modu: ekran isigi 02:00'de kapanir
#define GECE_BITIS        7     // 07:00'de geri acilir
#define POT_OLU_BOLGE     12
#define SOV_SURE          65000UL     // yilbasi sovu suresi (sarki iki tur)
#define LED_NEFES_MS      3000UL      // LED'in bir yumusak yanip sonme turu
#define WIFI_GUC_DBM      17.0f

#define PERIYODIK_MS      60000UL     // Worker'a periyodik paket
#define TEKRAR_MS         10000UL     // periyodik paket basarisiz olursa 10 sn sonra tekrar dene
#define ALARM_ILK_MS      3000UL      // alarm paketi ilk 3 deneme araligi (ms)
#define ALARM_UZUN_MS     30000UL     // alarm paketi 3. denemeden sonraki aralik (ms)
#define DENEME_PERIYODIK  2
#define DENEME_ALARM_HIZLI 3
#define WORKER_TIMEOUT_MS 2500        // sunucu yanitini bekleme suresi (ms); TLS el sikismasini sinirlamaz
#define OTA_ILK_MS        (2UL * 60 * 1000)
#define OTA_ARALIK_MS     (30UL * 60 * 1000)
#define VERI_ESKI_MS      (5UL * 60 * 1000)   // DHT 5 dk gecerli okuma vermezse null yollanir
// =======================================================

#if DEBUG
#define DBG(...) Serial.printf(__VA_ARGS__)
#else
#define DBG(...)
#endif

// ---------- cihazin flash'inda saklanan ayarlar ----------
// Cfg yapisi ve CFG_MAGIC BILEREK degistirilmedi: OTA sonrasi kayitli WiFi ayari SILINMEZ.
struct Cfg {
  uint32_t magic;
  char     ssid[33];
  char     pass[64];
  uint8_t  espVar;      // KULLANILMIYOR (eski ESP-NOW); EEPROM duzeni bozulmasin diye duruyor
  uint8_t  espMac[6];   // KULLANILMIYOR
};
const uint32_t CFG_MAGIC = 0x504E4D43;   // "PNMC"
Cfg  cfg;
bool cfgVar = false;

// Worker ayarlari Cfg'den hemen sonraki EEPROM bolumunde saklanir.
struct WorkerCfg {
  uint32_t magic;
  char     url[96];     // ornek: https://masa-modulu.xxx.workers.dev (sonunda / olmadan)
  char     key[64];     // X-Anahtar degeri
  char     cihaz[24];   // ornek: nodemcu-1
};
const uint32_t WORKER_MAGIC = 0x50574B31;   // "PWK1"
WorkerCfg wcfg;
bool workerVar = false;

// ---------- nesneler / durum ----------
LiquidCrystal_I2C* lcd = nullptr;
uint8_t lcdAdres = 0x27;
DHT dht(DHT_PIN, DHT_TYPE);

float sicaklik = 0, nem = 0;
bool  dhtVar = false;
unsigned long t_dhtGecerli = 0;

bool gazAlarm = false, wifiAcik = false;
int  tetikSayac = 0, temizSayac = 0, alarmAdim = 0;
int  sonPot = -100;
float potFiltre = 0;
unsigned long simGazBitis = 0;

unsigned long t_dht = 0, t_mq = 0, t_ekran = 0, t_buz = 0, t_pot = 0,
              t_lcdKontrol = 0, t_lcdReinit = 0, t_periyodik = 0, t_ota = 0,
              t_wifiDene = 0, wifiBackoff = 5000;
bool otaIlkYapildi = false, otaIstek = false;

// Worker gonderim durumu
uint8_t sonDurum = 0;                // 0 = henuz yok, 1 = OK (W), 2 = hata (!)
unsigned long wOk = 0, wHata = 0;
int wSonHttp = 0;
struct Gonderim { bool aktif; uint8_t tur; uint8_t gaz; uint16_t sayac; uint16_t deneme; unsigned long son; } gnd = {false, 0, 0, 0, 0, 0};
bool bitisBekliyor = false;          // alarm paketi gitmeden gaz biterse bitis (tur=0,gaz=0) siraya alinir
uint16_t paketSayac = 0;
bool isinmaBitti = false;            // MQ isinmasi (millis tasmasindan etkilenmesin diye bayrak)
bool lcdSaglam = true;

// yilbasi sovu
bool sovAktif = false, sovYapildi = false;
unsigned long t_sov = 0, t_nota = 0, notaSure = 0;
int  notaNo = 0;
const uint16_t NOTA[][2] = {
  {392,250}, {659,250}, {587,250}, {523,250},
  {392,750}, {392,125}, {392,125},
  {392,250}, {659,250}, {587,250}, {523,250},
  {440,1000},
  {440,250}, {698,250}, {659,250}, {587,250},
  {494,1000},
  {784,250}, {784,250}, {698,250}, {587,250},
  {659,1000},
  {392,250}, {659,250}, {587,250}, {523,250},
  {392,1000},
  {392,250}, {659,250}, {587,250}, {523,250},
  {440,1000},
  {440,250}, {698,250}, {659,250}, {587,250},
  {784,250}, {784,250}, {784,250}, {784,250},
  {880,250}, {784,250}, {698,250}, {587,250},
  {523,1000},
  {659,250}, {659,250}, {659,500},
  {659,250}, {659,250}, {659,500},
  {659,250}, {784,250}, {523,375}, {587,125},
  {659,1000},
  {698,250}, {698,250}, {698,375}, {698,125},
  {698,250}, {659,250}, {659,250}, {659,125}, {659,125},
  {659,250}, {587,250}, {587,250}, {659,250},
  {587,500}, {784,500},
  {659,250}, {659,250}, {659,500},
  {659,250}, {659,250}, {659,500},
  {659,250}, {784,250}, {523,375}, {587,125},
  {659,1000},
  {698,250}, {698,250}, {698,375}, {698,125},
  {698,250}, {659,250}, {659,250}, {659,125}, {659,125},
  {784,250}, {784,250}, {698,250}, {587,250},
  {523,1000},
};
const int NOTA_SAYISI = sizeof(NOTA) / sizeof(NOTA[0]);

String satir;

// ---------- yardimcilar ----------
bool saatHazir() { return time(nullptr) > 1700000000; }
bool dhtTaze() { return dhtVar && (millis() - t_dhtGecerli < VERI_ESKI_MS); }

// ---------------- ayarlar (EEPROM) ----------------
void cfgYukle() {
  EEPROM.begin(sizeof(Cfg) + sizeof(WorkerCfg));
  EEPROM.get(0, cfg);
  if (cfg.magic != CFG_MAGIC) {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = CFG_MAGIC;
    cfgVar = false;
  } else {
    cfg.ssid[sizeof cfg.ssid - 1] = 0;
    cfg.pass[sizeof cfg.pass - 1] = 0;
    cfgVar = cfg.ssid[0] != 0;
  }

  EEPROM.get(sizeof(Cfg), wcfg);
  if (wcfg.magic != WORKER_MAGIC) {
    memset(&wcfg, 0, sizeof wcfg);
    wcfg.magic = WORKER_MAGIC;
    strlcpy(wcfg.cihaz, "nodemcu-1", sizeof wcfg.cihaz);
    workerVar = false;
  } else {
    wcfg.url[sizeof wcfg.url - 1] = 0;
    wcfg.key[sizeof wcfg.key - 1] = 0;
    wcfg.cihaz[sizeof wcfg.cihaz - 1] = 0;
    if (!wcfg.cihaz[0]) strlcpy(wcfg.cihaz, "nodemcu-1", sizeof wcfg.cihaz);
    workerVar = (wcfg.url[0] != 0 && wcfg.key[0] != 0);
  }
}

void cfgKaydet() {
  cfg.magic = CFG_MAGIC;
  wcfg.magic = WORKER_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.put(sizeof(Cfg), wcfg);
  EEPROM.commit();
}

// ---------------- LCD ----------------
bool geceModu() {
  if (gazAlarm || sovAktif || !saatHazir()) return false;
  time_t t = time(nullptr);
  struct tm z;
  localtime_r(&t, &z);
  return z.tm_hour >= GECE_BASLA && z.tm_hour < GECE_BITIS;
}

void isikAyarla() {
  if (!lcd) return;
  if (geceModu()) lcd->noBacklight();
  else            lcd->backlight();
}

bool lcdVarMi() {
  Wire.beginTransmission(lcdAdres);
  return Wire.endTransmission() == 0;
}

void i2cKur() {
  pinMode(SDA_PIN, INPUT_PULLUP);
  pinMode(SCL_PIN, INPUT_PULLUP);
  delay(5);
  if (digitalRead(SDA_PIN) == LOW) {
    pinMode(SCL_PIN, OUTPUT);
    for (int i = 0; i < 9; i++) {
      digitalWrite(SCL_PIN, LOW);  delayMicroseconds(10);
      digitalWrite(SCL_PIN, HIGH); delayMicroseconds(10);
    }
  }
  delay(30);
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);
  Wire.setClockStretchLimit(3000);
  delay(50);
}

void lcdReinit() {
  i2cKur();
  if (lcd) { delete lcd; lcd = nullptr; }
  lcd = new LiquidCrystal_I2C(lcdAdres, 16, 2);
  lcd->init();
  delay(20);
  isikAyarla();
  t_ekran = 0;
}

void lcdBaslat() {
  i2cKur();
  lcdAdres = 0x27;
  if (!lcdVarMi()) {
    lcdAdres = 0x3F;
    if (!lcdVarMi()) lcdAdres = 0x27;
  }
  lcdReinit();
  lcd->clear();
  lcdSaglam = lcdVarMi();
  DBG("[LCD] adres 0x%02X, yanit %s\n", lcdAdres, lcdSaglam ? "VAR" : "YOK");
}

void lcdYaz(int sat, String s) {
  if (!lcd) return;
  while ((int)s.length() < 16) s += " ";
  lcd->setCursor(0, sat);
  lcd->print(s.substring(0, 16));
}

// ---------------- Buzzer ----------------
void bipBasari() {
  tone(BUZZER_PIN, 3500, 80); delay(120);
  tone(BUZZER_PIN, 4500, 80); delay(120);
  noTone(BUZZER_PIN);
}

void alarmBuzzer(unsigned long simdi) {
  if (!gazAlarm) return;
  if (alarmAdim == 0 && simdi - t_buz >= BUZ_SURE) {
    tone(BUZZER_PIN, 4000, 100);
    t_buz = simdi;
    alarmAdim = 1;
  } else if (alarmAdim == 1 && simdi - t_buz >= 150) {
    tone(BUZZER_PIN, 3000, 100);
    t_buz = simdi;
    alarmAdim = 0;
  }
}

// ---------------- Cloudflare Worker (HTTPS POST /api/veri) ----------------
bool workerGonder(uint8_t tur, uint8_t gazVal, uint16_t sayac) {
  if (!workerVar) { DBG("[WORKER] ayar yok (worker / anahtar)\n"); return false; }
  if (WiFi.status() != WL_CONNECTED) { DBG("[WORKER] WiFi yok\n"); return false; }
  if (ESP.getMaxFreeBlockSize() < 18000) { DBG("[WORKER] heap parcali (%u)\n", ESP.getMaxFreeBlockSize()); return false; }

  char sBuf[12], nBuf[12], body[160];
  if (dhtTaze()) {
    snprintf(sBuf, sizeof sBuf, "%.1f", sicaklik);
    snprintf(nBuf, sizeof nBuf, "%.1f", nem);
  } else {
    strlcpy(sBuf, "null", sizeof sBuf);
    strlcpy(nBuf, "null", sizeof nBuf);
  }
  // Worker sozlesmesi: i = sayac (0-65535), k = calisma suresi (sn), f = yazilim surumu
  snprintf(body, sizeof body,
           "{\"c\":\"%s\",\"s\":%s,\"n\":%s,\"g\":%u,\"t\":%u,\"i\":%u,\"k\":%lu,\"f\":%d}",
           wcfg.cihaz, sBuf, nBuf, gazVal, tur, sayac, (unsigned long)(millis() / 1000), FW_VERSION);

  String url = String(wcfg.url) + "/api/veri";
  BearSSL::WiFiClientSecure client;
  // GUVENLIK UYARISI: TLS sertifika dogrulamasi kapali (setInsecure).
  // X-Anahtar bu baglantida gonderildiginden guvenilmeyen aglarda MITM riski vardir.
  // ESP8266 3.1.2 icin kok sertifika (TrustAnchor) eklenemedigi surece yalnizca guvenli ev aginda kullanin.
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) {
    wHata++;
    wSonHttp = -1;
    DBG("[WORKER] baglanti kurulamadi\n");
    return false;
  }
  http.setTimeout(WORKER_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Anahtar", wcfg.key);
  int code = http.POST(body);
  http.end();

  wSonHttp = code;
  if (code == 200 || code == 201) {
    wOk++;
    DBG("[WORKER] OK (%d) #%u tur=%u\n", code, sayac, tur);
    return true;
  }
  wHata++;
  DBG("[WORKER] HATA (%d) #%u tur=%u\n", code, sayac, tur);
  return false;
}

void gonderIstek(uint8_t tur) {
  if (gnd.aktif && gnd.tur == 1 && tur == 0) {
    if (!gazAlarm) bitisBekliyor = true;   // alarm paketi HTTP 200 almadan bitis onu ezmesin
    return;
  }
  if (tur == 1) bitisBekliyor = false;     // yeni alarm basladiysa eski bekleyen bitisi temizle
  gnd.aktif = true;
  gnd.tur = tur;
  gnd.gaz = gazAlarm ? 1 : 0;
  gnd.sayac = ++paketSayac;
  gnd.deneme = 0;
  gnd.son = 0;
}

void gonderIsle(unsigned long simdi) {
  if (!gnd.aktif) return;
  if (!workerVar) { gnd.aktif = false; sonDurum = 0; return; }
  if (!wifiAcik) {
    if (gnd.tur == 0) { gnd.aktif = false; sonDurum = 2; }
    return;
  }
  bool alarmPaketi = (gnd.tur == 1);
  unsigned long aralik = alarmPaketi
      ? ((gnd.deneme < DENEME_ALARM_HIZLI) ? ALARM_ILK_MS : ALARM_UZUN_MS)
      : TEKRAR_MS;
  if (gnd.deneme > 0 && simdi - gnd.son < aralik) return;
  if (!alarmPaketi && gnd.deneme >= DENEME_PERIYODIK) {
    gnd.aktif = false;
    sonDurum = 2;
    return;
  }
  // POST sirasinda bloklamada ses/isik kesilmesin diye gazAlarm varsa surekli tone + LED acik tutulur.
  bool alarmSesTut = gazAlarm;
  if (alarmSesTut) {
    ekranGuncelle();
    analogWrite(LED_PIN, 1023);
    tone(BUZZER_PIN, 4000);
  }
  bool ok = workerGonder(gnd.tur, gnd.gaz, gnd.sayac);
  if (alarmSesTut) {
    noTone(BUZZER_PIN);
    alarmAdim = 0;
    t_buz = millis() - BUZ_SURE;
  }
  gnd.deneme++;
  gnd.son = millis();
  if (ok) {
    sonDurum = 1;
    if (alarmPaketi && bitisBekliyor) {    // alarm ulasti, simdi siradaki bitis paketini yolla
      bitisBekliyor = false;
      gnd.tur = 0;
      gnd.gaz = 0;
      gnd.sayac = ++paketSayac;
      gnd.deneme = 0;
      gnd.son = 0;
      gnd.aktif = true;
    } else {
      gnd.aktif = false;
    }
  } else {
    sonDurum = 2;
    // Alarm paketi (tur == 1) HTTP 200/201 donene kadar dusurulmez (3 sn -> 30 sn aralikla devam eder).
  }
}

// ---------------- Yilbasi ----------------
void sovBaslat() {
  if (gazAlarm) return;
  sovAktif = true;
  t_sov = millis();
  notaNo = 0; notaSure = 0; t_nota = millis();
  t_ekran = 0;
}

void sovBitir() {
  sovAktif = false;
  if (!gazAlarm) noTone(BUZZER_PIN);
  sonPot = -100;
  t_ekran = 0;
}

void sovIsle(unsigned long simdi) {
  if (saatHazir()) {
    time_t t = time(nullptr);
    struct tm z;
    localtime_r(&t, &z);
    bool geceYarisi = (z.tm_mon == 0 && z.tm_mday == 1 && z.tm_hour == 0 && z.tm_min == 0);
    if (!geceYarisi) sovYapildi = false;
    else if (!sovYapildi && !gazAlarm) { sovYapildi = true; sovBaslat(); }
  }
  if (!sovAktif) return;
  simdi = millis();
  if (gazAlarm || simdi - t_sov >= SOV_SURE) { sovBitir(); return; }
  if (simdi - t_nota >= notaSure) {
    t_nota += notaSure;
    if (notaNo >= NOTA_SAYISI) { notaNo = 0; notaSure = 800; noTone(BUZZER_PIN); return; }
    tone(BUZZER_PIN, NOTA[notaNo][0], NOTA[notaNo][1] * 9 / 10);
    notaSure = NOTA[notaNo][1];
    notaNo++;
  }
}

// ---------------- Ekran ----------------
void ekranGuncelle() {
  isikAyarla();
  if (gazAlarm) {
    lcdYaz(0, "!!GAZ UYARISI!!");
    lcdYaz(1, " DIKKAT DIKKAT ");
    return;
  }
  if (sovAktif) {
    char yil[17] = "   YENI YIL";
    if (saatHazir()) {
      time_t t = time(nullptr);
      struct tm z;
      localtime_r(&t, &z);
      snprintf(yil, sizeof yil, "      %d", z.tm_year + 1900 + (z.tm_mon > 0 ? 1 : 0));
    }
    lcdYaz(0, "  MUTLU YILLAR");
    lcdYaz(1, String(yil));
    return;
  }
  char line0[17], line1[17];
  const char* wifiKar = wifiAcik ? "ON" : "OFF";
  if (saatHazir()) {
    time_t t = time(nullptr);
    struct tm z;
    localtime_r(&t, &z);
    snprintf(line0, sizeof line0, "%02d:%02d %02d/%02d %s", z.tm_hour, z.tm_min, z.tm_mday, z.tm_mon + 1, wifiKar);
  } else {
    snprintf(line0, sizeof line0, "--:-- --/-- %s", wifiKar);
  }
  if (saatHazir()) {
    time_t t = time(nullptr);
    struct tm z;
    localtime_r(&t, &z);
    if (z.tm_mon == 11 && z.tm_mday == 31) {
      long kalan = 86400L - (z.tm_hour * 3600L + z.tm_min * 60L + z.tm_sec);
      snprintf(line0, sizeof line0, "YilBasi %02d:%02d:%02d", (int)(kalan / 3600), (int)(kalan / 60 % 60), (int)(kalan % 60));
    }
  }
  // W = Worker OK, ! = gonderim hatasi, - = Worker ayarsiz/henuz yok
  char wrk = (sonDurum == 1 ? 'W' : (sonDurum == 2 ? '!' : '-'));
  char sic[12], nm[8];
  if (dhtTaze()) { snprintf(sic, sizeof sic, "%.1fC", sicaklik); snprintf(nm, sizeof nm, "%d%%", (int)nem); }
  else           { snprintf(sic, sizeof sic, "--.-C"); snprintf(nm, sizeof nm, "--%%"); }
  snprintf(line1, sizeof line1, " %s %s", sic, nm);
  String s1 = String(line1);
  while (s1.length() < 15) s1 += " ";
  s1 = s1.substring(0, 15) + String(wrk);
  lcdYaz(0, String(line0));
  lcdYaz(1, s1);
}

// ---------------- Gaz sensoru ----------------
void gazIsle(unsigned long simdi) {
  if (!isinmaBitti && simdi >= MQ_ISINMA) isinmaBitti = true;
  if (simdi - t_mq >= MQ_SURE) {
    t_mq = simdi;
    bool sim = (simGazBitis != 0 && (long)(simGazBitis - simdi) > 0);
    if (simGazBitis != 0 && !sim) simGazBitis = 0;
    bool tetik = (digitalRead(MQ_PIN) == LOW);
    if (!isinmaBitti) tetik = false;
    if (sim) tetik = true;
    if (tetik) { if (tetikSayac < 100) tetikSayac++; temizSayac = 0; }
    else       { if (temizSayac < 100) temizSayac++; tetikSayac = 0; }

    bool eski = gazAlarm;
    if (!gazAlarm && tetikSayac >= 2)      gazAlarm = true;
    else if (gazAlarm && temizSayac >= 8)  gazAlarm = false;

    if (gazAlarm != eski) {
      alarmAdim = 0;
      t_buz = simdi - BUZ_SURE;
      sonPot = -100;
      if (!gazAlarm) noTone(BUZZER_PIN);
      DBG("[GAZ] alarm %s\n", gazAlarm ? "BASLADI" : "bitti");
      ekranGuncelle();                        // once yerel alarm/ekran
      gonderIstek(gazAlarm ? 1 : 0);          // sonra Worker'a bildir
      t_periyodik = simdi;
    }
  }
  alarmBuzzer(simdi);
}

// ---------------- internet OTA ----------------
void otaIlerleme(int cur, int total) {
  static int sonYuzde = -1;
  gazIsle(millis());
  if (gazAlarm) {
    DBG("[OTA] gaz alarmi, guncelleme iptal\n");
    ESP.restart();
  }
  int y = total ? (int)((long)cur * 100 / total) : 0;
  if (y != sonYuzde) {
    sonYuzde = y;
    lcdYaz(1, "% " + String(y));
  }
}

void otaKontrol() {
  if (WiFi.status() != WL_CONNECTED) { DBG("[OTA] WiFi yok\n"); return; }
  if (sovAktif) return;
  if (gazAlarm || tetikSayac > 0) { DBG("[OTA] gaz alarmi/tetik var, ertelendi\n"); return; }
  if (ESP.getMaxFreeBlockSize() < 18000) { DBG("[OTA] heap parcali (%u), atlandi\n", ESP.getMaxFreeBlockSize()); return; }

  String json;
  {
    BearSSL::WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, String(OTA_JSON_URL) + "?t=" + millis())) { DBG("[OTA] baglanti kurulamadi\n"); return; }
    http.useHTTP10(true);
    http.setTimeout(5000);
    int code = http.GET();
    if (code == 200) json = http.getString();
    http.end();
    if (code != 200) { DBG("[OTA] json hata %d\n", code); return; }
  }

  int vi = json.indexOf("\"version\"");
  int ui = json.indexOf("\"url\"");
  if (vi < 0 || ui < 0) { DBG("[OTA] json bozuk\n"); return; }
  int uzakSurum = json.substring(json.indexOf(':', vi) + 1).toInt();
  int q1 = json.indexOf('"', json.indexOf(':', ui) + 1);
  int q2 = (q1 < 0) ? -1 : json.indexOf('"', q1 + 1);
  if (q1 < 0 || q2 < 0) { DBG("[OTA] json url bozuk\n"); return; }
  String binUrl = json.substring(q1 + 1, q2);
  if (!binUrl.startsWith(OTA_URL_ONEKI)) { DBG("[OTA] url izinli degil\n"); return; }

  DBG("[OTA] mevcut=%d uzak=%d\n", FW_VERSION, uzakSurum);
  if (uzakSurum <= FW_VERSION) return;

  DBG("[OTA] indiriliyor: %s\n", binUrl.c_str());
  analogWrite(LED_PIN, 0);
  noTone(BUZZER_PIN);
  lcdYaz(0, "GUNCELLENIYOR..");
  lcdYaz(1, "% 0");

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  ESPhttpUpdate.rebootOnUpdate(true);
  ESPhttpUpdate.onProgress(otaIlerleme);
  t_httpUpdate_return r = ESPhttpUpdate.update(client, binUrl);
  if (r == HTTP_UPDATE_FAILED) DBG("[OTA] HATA (%d): %s\n", ESPhttpUpdate.getLastError(), ESPhttpUpdate.getLastErrorString().c_str());
  else DBG("[OTA] guncelleme yok\n");
  lcdYaz(0, r == HTTP_UPDATE_FAILED ? "Guncelleme HATA" : "Guncelleme yok");
  t_lcdKontrol = millis();
  sonPot = -100;
  t_ekran = 0;
}

void yardim() {
  Serial.println(F("Komutlar: yardim | durum | mac | ekran | yilbasi | ssid <ad> | sifre <sifre> | worker <url> | anahtar <key> | cihaz <id> | gonder | kaydet | ota | gaztest | sifirla"));
}

void durum() {
  Serial.printf("Surum       : fw %d\n", FW_VERSION);
  Serial.printf("WiFi adi    : %s\n", cfg.ssid[0] ? cfg.ssid : "(yok)");
  Serial.printf("WiFi sifre  : %s\n", cfg.pass[0] ? "ayarli" : "(yok)");
  Serial.printf("WiFi        : %s", wifiAcik ? "bagli" : "BAGLI DEGIL");
  if (wifiAcik) Serial.printf("  IP %s  RSSI %d  kanal %d", WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  Serial.println();
  Serial.printf("Worker URL  : %s\n", wcfg.url[0] ? wcfg.url : "(yok)");
  Serial.printf("Worker key  : %s\n", wcfg.key[0] ? "ayarli" : "(yok)");
  Serial.printf("Cihaz ID    : %s\n", wcfg.cihaz[0] ? wcfg.cihaz : "(yok)");
  Serial.printf("Worker tx   : ok %lu hata %lu son_http %d\n", wOk, wHata, wSonHttp);
  Serial.printf("Worker durum: %s\n",
                sonDurum == 1 ? "OK" : (sonDurum == 2 ? "HATA" : "henuz gonderilmedi"));
  Serial.printf("Kendi MAC   : %s\n", WiFi.macAddress().c_str());
  Serial.printf("Sicaklik/Nem: %s\n", dhtTaze() ? (String(sicaklik, 1) + " C, %" + String(nem, 0)).c_str() : "okunamadi");
  Serial.printf("Gaz alarmi  : %s\n", gazAlarm ? "VAR" : "yok");
  Serial.printf("Saat        : %s\n", saatHazir() ? "alindi" : "yok");
  Serial.printf("Bos heap    : %u (en buyuk blok %u)\n", ESP.getFreeHeap(), ESP.getMaxFreeBlockSize());
}

void komut(String s) {
  s.trim();
  if (!s.length()) return;
  int sp = s.indexOf(' ');
  String k = (sp < 0) ? s : s.substring(0, sp);
  String arg = (sp < 0) ? "" : s.substring(sp + 1);
  arg.trim();
  k.toLowerCase();

  if (k == "yardim" || k == "help") yardim();
  else if (k == "durum" || k == "goster") durum();
  else if (k == "mac") Serial.println(WiFi.macAddress());
  else if (k == "ekran") {
    lcdReinit(); lcdSaglam = lcdVarMi();
    lcdYaz(0, "EKRAN TESTI"); lcdYaz(1, "adres 0x" + String(lcdAdres, HEX));
    Serial.printf("[LCD] adres 0x%02X, yanit %s\n", lcdAdres, lcdSaglam ? "VAR" : "YOK");
  }
  else if (k == "yilbasi") {
    sovBaslat();
    Serial.println(sovAktif ? "Yilbasi sovu (65 sn)" : "Gaz alarmi var, sov acilmadi");
  }
  else if (k == "ssid") {
    if (!arg.length() || arg.length() > 32) { Serial.println("HATA: ssid 1-32 karakter"); return; }
    strlcpy(cfg.ssid, arg.c_str(), sizeof cfg.ssid);
    Serial.println("tamam, 'kaydet' yaz");
  } else if (k == "sifre") {
    if (arg.length() > 63) { Serial.println("HATA: sifre en fazla 63 karakter"); return; }
    strlcpy(cfg.pass, arg.c_str(), sizeof cfg.pass);
    Serial.println("tamam, 'kaydet' yaz");
  } else if (k == "worker") {
    if (!arg.startsWith("https://") && !arg.startsWith("http://")) { Serial.println("HATA: https://... gir"); return; }
    while (arg.endsWith("/")) arg.remove(arg.length() - 1);
    if (arg.length() >= sizeof(wcfg.url)) { Serial.println("HATA: url cok uzun"); return; }
    strlcpy(wcfg.url, arg.c_str(), sizeof wcfg.url);
    workerVar = (wcfg.url[0] != 0 && wcfg.key[0] != 0);
    Serial.println("tamam, 'kaydet' yaz");
  } else if (k == "anahtar") {
    if (!arg.length() || arg.length() >= sizeof(wcfg.key)) { Serial.println("HATA: anahtar 1-63 karakter"); return; }
    strlcpy(wcfg.key, arg.c_str(), sizeof wcfg.key);
    workerVar = (wcfg.url[0] != 0 && wcfg.key[0] != 0);
    Serial.println("tamam, 'kaydet' yaz");
  } else if (k == "cihaz") {
    if (!arg.length() || arg.length() >= sizeof(wcfg.cihaz)) { Serial.println("HATA: cihaz 1-23 karakter"); return; }
    strlcpy(wcfg.cihaz, arg.c_str(), sizeof wcfg.cihaz);
    Serial.println("tamam, 'kaydet' yaz");
  } else if (k == "gonder") {
    gonderIstek(0);
    Serial.println("[WORKER] test paketi sirada");
  } else if (k == "kaydet") {
    cfgKaydet();
    Serial.println("Kaydedildi, yeniden baslatiliyor...");
    delay(300);
    ESP.restart();
  } else if (k == "ota") {
    otaIstek = true;
    Serial.println("[OTA] simdi kontrol edilecek");
  } else if (k == "gaztest") {
    simGazBitis = millis() + 8000;
    Serial.println("Sahte gaz alarmi 8 sn (ekran, buzzer, LED ve Worker yolu denenir)");
  } else if (k == "sifirla") {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = CFG_MAGIC;
    memset(&wcfg, 0, sizeof wcfg);
    wcfg.magic = WORKER_MAGIC;
    strlcpy(wcfg.cihaz, "nodemcu-1", sizeof wcfg.cihaz);
    cfgKaydet();
    Serial.println("Ayarlar silindi, yeniden baslatiliyor...");
    delay(300);
    ESP.restart();
  } else {
    Serial.println("Bilinmeyen komut. 'yardim' yaz.");
  }
}

void seriOku() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { komut(satir); satir = ""; }
    else if (satir.length() < 160) satir += c;
  }
}

// ---------------- WiFi ----------------
void wifiBaslat() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  if (cfgVar) {
    WiFi.begin(cfg.ssid, cfg.pass);
    DBG("[WiFi] baglaniyor: %s\n", cfg.ssid);
  } else {
    DBG("[WiFi] ayar yok, cevrimdisi mod. Seri'den: ssid, sifre, kaydet\n");
  }
  t_wifiDene = millis();
  wifiBackoff = 10000;
}

void wifiIsle(unsigned long simdi) {
  bool bagli = (WiFi.status() == WL_CONNECTED);
  if (bagli != wifiAcik) {
    wifiAcik = bagli;
    if (bagli) {
      wifiBackoff = 10000;
      WiFi.setSleepMode(WIFI_NONE_SLEEP);
      WiFi.setOutputPower(WIFI_GUC_DBM);
      configTime(3 * 3600, 0, "pool.ntp.org", "time.google.com", "time.windows.com");
      DBG("[WiFi] baglandi: IP %s kanal %d RSSI %d\n", WiFi.localIP().toString().c_str(), WiFi.channel(), WiFi.RSSI());
      if (gazAlarm) gonderIstek(1);
    } else {
      DBG("[WiFi] baglanti koptu\n");
      t_wifiDene = simdi;
      wifiBackoff = 10000;
    }
    ekranGuncelle();
  }
  if (!bagli && cfgVar && simdi - t_wifiDene >= wifiBackoff) {
    t_wifiDene = simdi;
    wifiBackoff = (wifiBackoff * 2 > 60000UL) ? 60000UL : wifiBackoff * 2;
    DBG("[WiFi] yeniden deneniyor (sonraki deneme %lu sn sonra)\n", wifiBackoff / 1000);
    WiFi.disconnect();
    WiFi.begin(cfg.ssid, cfg.pass);
  }
}

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.printf("\n\n== PORTAKAL fw %d ==\n", FW_VERSION);
  pinMode(MQ_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  noTone(BUZZER_PIN);
  pinMode(LED_PIN, OUTPUT);
  analogWriteRange(1023);
  analogWriteFreq(1000);
  analogWrite(LED_PIN, 0);

  isinmaBitti = (ESP.getResetInfoPtr()->reason == REASON_SOFT_RESTART);
  cfgYukle();
  delay(500);
  lcdBaslat();
  dht.begin();

  lcdYaz(0, "fw " + String(FW_VERSION));
  lcdYaz(1, "");
  bipBasari();
  delay(1200);
  lcd->clear();

  wifiBaslat();
  t_lcdReinit = t_lcdKontrol = millis();
  t_periyodik = millis() - PERIYODIK_MS + 15000;
  t_ota = millis();
  yardim();
}

void loop() {
  unsigned long simdi = millis();
  seriOku();
  wifiIsle(simdi);

  // Gaz sensoru + buzzer
  gazIsle(simdi);

  sovIsle(simdi);

  // Pot -> LED
  if (simdi - t_pot >= POT_SURE) {
    t_pot = simdi;
    if (gazAlarm) {
      analogWrite(LED_PIN, ((simdi / 250) % 2) ? 1023 : 0);
    } else if (sovAktif) {
      unsigned long f = millis() % LED_NEFES_MS, yari = LED_NEFES_MS / 2;
      long v = (long)((f < yari ? f : LED_NEFES_MS - f) * 1023UL / yari);
      analogWrite(LED_PIN, (int)(v * v / 1023));
    } else {
      potFiltre += (analogRead(POT_PIN) - potFiltre) * 0.35f;
      int p = (int)(potFiltre + 0.5f);
      if (p <= POT_OLU_BOLGE)              p = 0;
      else if (p >= 1023 - POT_OLU_BOLGE)  p = 1023;
      else p = map(p, POT_OLU_BOLGE, 1023 - POT_OLU_BOLGE, 0, 1023);

      if (p != sonPot && (abs(p - sonPot) > 3 || p == 0 || p == 1023)) {
        sonPot = p;
        int parlak = (int)(((long)p * p) / 1023);
        analogWrite(LED_PIN, parlak);
      }
    }
  }

  // DHT11
  if (simdi - t_dht >= DHT_SURE) {
    t_dht = simdi;
    float yT = dht.readTemperature();
    float yH = dht.readHumidity();
    if (!isnan(yT) && !isnan(yH)) {
      sicaklik = yT;
      nem = yH;
      dhtVar = true;
      t_dhtGecerli = simdi;
    }
  }

  // Worker'a periyodik paket + tekrar mantigi
  if (simdi - t_periyodik >= PERIYODIK_MS) {
    t_periyodik = simdi;
    gonderIstek(0);
  }
  gonderIsle(simdi);

  // LCD saglik kontrolu
  if (simdi - t_lcdKontrol >= LCD_KONTROL_SURE) {
    t_lcdKontrol = simdi;
    lcdSaglam = lcdVarMi();
    if (!lcdSaglam) {
      lcdAdres = (lcdAdres == 0x27) ? 0x3F : 0x27;
      if (lcdVarMi()) { lcdReinit(); lcdSaglam = true; }
      else { lcdAdres = (lcdAdres == 0x27) ? 0x3F : 0x27; }
      t_lcdReinit = simdi;
    }
  }
  if (simdi - t_lcdReinit >= LCD_REINIT_SURE) {
    lcdReinit();
    t_lcdReinit = simdi;
  }

  // Ekran
  if (simdi - t_ekran >= 1000) {
    t_ekran = simdi;
    ekranGuncelle();
  }

  // Internet OTA zamanlamasi
  if (otaIstek) {
    otaIstek = false;
    otaIlkYapildi = true;
    t_ota = simdi;
    otaKontrol();
  } else if (AUTO_OTA && wifiAcik && simdi - t_ota >= (otaIlkYapildi ? OTA_ARALIK_MS : OTA_ILK_MS)) {
    otaIlkYapildi = true;
    t_ota = simdi;
    otaKontrol();
  }

  delay(10);
}
