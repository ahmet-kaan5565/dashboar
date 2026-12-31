/*
 * PORTAKAL v3 - NodeMCU (ESP8266) ev hava istasyonu + gaz alarmi
 *
 * Yaptiklari:
 *   - DHT11 sicaklik/nem, MQ gaz alarmi (isinma + debounce), 16x2 I2C LCD (saat, tarih, T/H, durum)
 *   - Pot ile LED serit parlakligi (D7 -> MOSFET modulu, 1 kHz PWM, gamma), gazda LED yanip soner
 *   - Pasif buzzer alarmi (non-blocking)
 *   - WiFi (non-blocking, ustel geri cekilmeli yeniden baglanma) + NTP saat (TR = UTC+3)
 *   - Kablolu seri hatla (D3/D4, 9600) ESP-01 gateway'e paket yollar (periyodik 60 sn + gaz alarmi aninda, ACK gelene kadar tekrar)
 *   - INTERNETTEN KENDINI GUNCELLER (OTA): GitHub'daki json'da yeni surum varsa .bin'i indirir
 *   - WiFi bilgisi ve ESP-01 MAC'i KODDA DEGIL, cihazin flash'inda (repo public!). Seri'den girilir.
 *   - WiFi/ESP-01 yokken de gaz alarmi yerel olarak (ekran + buzzer + LED) calisir.
 *
 * Arduino IDE:
 *   Kart  : "NodeMCU 1.0 (ESP-12E Module)"
 *   Flash : "4MB (FS:2MB OTA:~1019KB)"   <- internet OTA icin sart
 *   Kutuphaneler: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor",
 *                 "LiquidCrystal I2C" (Frank de Brabander). Baska kutuphane gerekmez.
 *
 * Seri Monitor (115200, Newline) komutlari:
 *   yardim | durum | mac | yilbasi | ssid <ad> | sifre <sifre> | kaydet | ota | gaztest | sifirla
 *   Ilk kurulum:  ssid EvWifi  ->  sifre ....  ->  kaydet
 *
 * OTA yayinlama:
 *   1) FW_VERSION'i artir, Sketch > "Export Compiled Binary".
 *   2) Cikan .bin'i repoda firmware/portakal_nodemcu.bin olarak yukle.
 *   3) firmware/portakal_nodemcu.json icindeki "version"i artirip push'la.
 *   Cihaz en gec 30 dk icinde bulur; Seri'ye `ota` yazarsan hemen kontrol eder.
 *   Gaz alarmi varken OTA YAPILMAZ. .bin'in icinde sifre vb. gizli bilgi YOKTUR (repo public).
 *   Guvenlik notu: GitHub'a TLS sertifikasi dogrulanmiyor; sadece sabit repo adresinden indirilir.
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
#include <SoftwareSerial.h>
#include <time.h>

// ======================= AYARLAR =======================
#ifndef FW_VERSION
#define FW_VERSION      1     // GitHub Actions derlerken -DFW_VERSION=<kosu no> verir; elle derlersen burayi artir
#endif
#define SURUM_AD        "16.5"   // yalnizca ekranda gorunen ad; OTA FW_VERSION ile kiyaslar
#define DEBUG           1     // 0 = seri ayrintilari kapali
#define OTA_JSON_URL    "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/portakal_nodemcu.json"
#define OTA_URL_ONEKI   "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/"
#define AUTO_OTA        1     // 0 = sadece `ota` komutuyla

// ESP-01'e veri yolu: KABLO (seri hat) ya da ESP-NOW (radyo). ESP-NOW kararsiz kaldigi icin kablo varsayilan.
//   D3 (TX) -> ESP-01 RX     |     ESP-01 TX -> D4 (RX)     |     GND - GND
#define KABLO_RX        D4
#define KABLO_TX        D3
#define KABLO_BAUD      9600  // ESP-01'deki SERI_BAUD ile ayni olmali (yazilim seri en fazla ~19200 guvenli)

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
#define WIFI_GUC_DBM      17.0f     // 10 dBm ESP-NOW paketini ESP-01'e ulastiramiyordu; 20.5 max

#define PERIYODIK_MS      60000UL     // ESP-01'e periyodik paket
#define TEKRAR_MS         600UL       // ACK gelmezse tekrar araligi
#define DENEME_PERIYODIK  5
#define DENEME_ALARM      5
#define OTA_ILK_MS        (2UL * 60 * 1000)
#define OTA_ARALIK_MS     (30UL * 60 * 1000)
#define VERI_ESKI_MS      (5UL * 60 * 1000)   // DHT 5 dk gecerli okuma vermezse pakette -999
// =======================================================

#if DEBUG
#define DBG(...) Serial.printf(__VA_ARGS__)
#else
#define DBG(...)
#endif

// ESP-01 gateway ile BIREBIR ayni olmali (17 bayt)
struct __attribute__((packed)) Paket {
  uint8_t  surum;
  uint8_t  tur;        // 0 = periyodik/durum, 1 = gaz alarmi baslangici
  float    sicaklik;   // -999 = gecersiz
  float    nem;        // -999 = gecersiz
  uint8_t  gaz;        // 1 = alarm aktif
  uint32_t calisma;    // sn
  uint16_t sayac;
};

// ---------- cihazin flash'inda saklanan ayarlar ----------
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

// ESP-NOW gonderim durumu
volatile bool    ackGeldi = false;
volatile uint8_t sonDurum = 0;       // 0 = henuz yok, 1 = ACK alindi, 2 = ulasmadi
struct Gonderim { bool aktif; uint8_t tur; uint8_t gaz; uint16_t sayac; uint16_t deneme; unsigned long son; } gnd = {false, 0, 0, 0, 0, 0};
uint16_t paketSayac = 0;
bool isinmaBitti = false;            // MQ isinmasi (millis tasmasindan etkilenmesin diye bayrak)
bool lcdSaglam = true;

// yilbasi sovu
bool sovAktif = false, sovYapildi = false;
unsigned long t_sov = 0, t_nota = 0, notaSure = 0;
int  notaNo = 0;
// Jingle Bells: kita + nakarat (Hz, ms); her satir bir olcu (1 sn)
const uint16_t NOTA[][2] = {
  // kita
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
  // nakarat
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

SoftwareSerial kablo;   // 'link' adi sistem fonksiyonuyla cakisir; pinler setup'ta begin() ile verilir
String kabloSatir;

// ---------- yardimcilar ----------
String macStr(const uint8_t* m) {
  char b[18];
  snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(b);
}

bool macOku(const String& s, uint8_t* out) {
  unsigned int b[6];
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return false;
  for (int i = 0; i < 6; i++) { if (b[i] > 255) return false; out[i] = (uint8_t)b[i]; }
  return true;
}

// Veri yolu hazir mi? Kablo icin WiFi gerekmez, ESP-NOW icin gerekir.

bool saatHazir() { return time(nullptr) > 1700000000; }
bool dhtTaze() { return dhtVar && (millis() - t_dhtGecerli < VERI_ESKI_MS); }

// ---------------- ayarlar (EEPROM) ----------------
void cfgYukle() {
  EEPROM.begin(sizeof(Cfg));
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
}

void cfgKaydet() {
  cfg.magic = CFG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

// ---------------- LCD ----------------
// Gece modu: saat biliniyorsa ve gaz alarmi yoksa GECE_BASLA..GECE_BITIS arasi arka isik kapali.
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
  if (digitalRead(SDA_PIN) == LOW) {       // SDA takili kalmissa kurtar (normalde hat yuksektir, dokunma)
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
  if (lcd) { delete lcd; lcd = nullptr; }    // adres degismis olabilir, nesneyi yeniden kur
  lcd = new LiquidCrystal_I2C(lcdAdres, 16, 2);
  lcd->init();
  delay(20);
  isikAyarla();       // gece modunda kapali, diger zamanlarda acik
  t_ekran = 0;        // yeniden baslatma ekrani siler; yazi ayni turda geri gelsin
}

void lcdBaslat() {
  i2cKur();
  lcdAdres = 0x27;
  if (!lcdVarMi()) {
    lcdAdres = 0x3F;
    if (!lcdVarMi()) lcdAdres = 0x27;    // hicbiri yoksa 0x27 ile devam et, saglik kontrolu tekrar dener
  }
  lcdReinit();
  lcd->clear();
  lcdSaglam = lcdVarMi();
  DBG("[LCD] adres 0x%02X, yanit %s\n", lcdAdres, lcdSaglam ? "VAR" : "YOK");
}

void lcdYaz(int sat, String s) {
  if (!lcd) return;      // ekran yoksa yazma denemesi zararsiz (NACK); bayrak yuzunden susmasin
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

// Non-blocking alarm: 4000 Hz bip, 150 ms sonra 3000 Hz bip, sonra bekleme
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

// Kablo cercevesi (duz yazi, bir satir):  $P,tur,sic*10,nem*10,gaz,calisma,sayac*HH
//   HH = '$' ile '*' arasindaki karakterlerin XOR'u (16'lik). -999 gecersiz olcum -> -9990.
uint8_t xorSum(const char* b, int n) { uint8_t x = 0; for (int i = 0; i < n; i++) x ^= (uint8_t)b[i]; return x; }

void kabloGonder(const Paket& p) {
  char b[72];
  int s10 = (p.sicaklik < -900) ? -9990 : (int)lroundf(p.sicaklik * 10.0f);
  int n10 = (p.nem < -900) ? -9990 : (int)lroundf(p.nem * 10.0f);
  int n = snprintf(b, sizeof b, "P,%u,%d,%d,%u,%lu,%u", p.tur, s10, n10, p.gaz, (unsigned long)p.calisma, p.sayac);
  if (n <= 0 || n >= (int)sizeof b) return;
  kablo.printf("$%s*%02X\n", b, xorSum(b, n));
}

// ESP-01'den gelen onay:  $A,sayac*HH
unsigned long kBayt = 0, kSatir = 0, kAckOk = 0, kAckKotu = 0;

void kabloSatirIsle(const String& s0) {
  kSatir++;
  int basla = s0.indexOf("$A,");          // onundeki cop baytlari at
  if (basla < 0) return;                 // ESP-01 log satirlarini yoksay
  String s = s0.substring(basla);
  DBG("[KABLO] rx: %s\n", s.c_str());
  int y = s.indexOf('*');
  if (y < 0 || (int)s.length() < y + 3) { kAckKotu++; return; }
  unsigned int hh = 0;
  if (sscanf(s.c_str() + y + 1, "%x", &hh) != 1) { kAckKotu++; return; }
  if (xorSum(s.c_str() + 1, y - 1) != (uint8_t)hh) { kAckKotu++; return; }
  unsigned int sayac = 0;
  if (sscanf(s.c_str() + 3, "%u", &sayac) != 1) { kAckKotu++; return; }
  kAckOk++;
  if (gnd.aktif && sayac == gnd.sayac) ackGeldi = true;              // beklenen onay
  else if (!gnd.aktif && sayac == gnd.sayac) sonDurum = 1;           // gec gelen onay ('!' ise duzelt)
}

void kabloOku() {
  while (kablo.available()) {
    char c = kablo.read();
    kBayt++;
    if (c == '\r') continue;
    if (c == '\n') { kabloSatirIsle(kabloSatir); kabloSatir = ""; }
    else if (kabloSatir.length() < 60) kabloSatir += c;
    else kabloSatir = "";                // cok uzun: cop veri, at
  }
}

void paketGonder() {
  Paket p;
  p.surum = 1;
  p.tur = gnd.tur;
  bool taze = dhtTaze();
  p.sicaklik = taze ? sicaklik : -999.0f;
  p.nem      = taze ? nem : -999.0f;
  p.gaz      = gnd.gaz;            // istek anindaki deger (tekrarlarda degismez)
  p.calisma  = millis() / 1000;
  p.sayac    = gnd.sayac;
  kabloGonder(p);
}

// Yeni bir mantiksal paket iste. Aktif alarmin bekleyen paketi periyodik paketle ezilmez;
// alarm bitis paketi (tur 0, gaz 0) bekleyen alarm paketinin yerine gecer.
void gonderIstek(uint8_t tur) {
  if (gnd.aktif && gnd.tur == 1 && tur == 0 && gazAlarm) return;
  gnd.aktif = true;
  gnd.tur = tur;
  gnd.gaz = gazAlarm ? 1 : 0;
  gnd.sayac = ++paketSayac;
  gnd.deneme = 0;
  gnd.son = 0;
  ackGeldi = false;
}

// Periyodik paket: en fazla DENEME_PERIYODIK deneme. ALARM paketi: ACK gelene kadar
// (ilk DENEME_ALARM deneme 800 ms arayla, sonra 5 sn arayla) tekrar eder ve
// WiFi/ESP-NOW hazir degilse beklemede kalir, atilmaz.
void gonderIsle(unsigned long simdi) {
  if (!gnd.aktif) return;
  if (ackGeldi) {
    ackGeldi = false;
    gnd.aktif = false;
    sonDurum = 1;
    DBG("[KABLO] ACK (#%u tur=%u)\n", gnd.sayac, gnd.tur);
    return;
  }
  bool alarmPaketi = (gnd.tur == 1);
  unsigned long aralik = (alarmPaketi && gnd.deneme >= DENEME_ALARM) ? 5000UL : TEKRAR_MS;
  if (gnd.deneme > 0 && simdi - gnd.son < aralik) return;
  if (!alarmPaketi && gnd.deneme >= DENEME_PERIYODIK) {
    gnd.aktif = false;
    sonDurum = 2;
    DBG("[KABLO] ulasmadi (#%u)\n", gnd.sayac);
    return;
  }
  paketGonder();
  gnd.deneme++;
  gnd.son = simdi;
  if (alarmPaketi && gnd.deneme == DENEME_ALARM) { sonDurum = 2; DBG("[KABLO] ALARM paketi henuz ulasmadi, denemeye devam\n"); }
}

// ---------------- Yilbasi ----------------
void sovBaslat() {
  if (gazAlarm) return;
  sovAktif = true;
  t_sov = millis();
  notaNo = 0; notaSure = 0; t_nota = millis();
  t_ekran = 0;                 // ekran hemen yenilensin
}

void sovBitir() {
  sovAktif = false;
  if (!gazAlarm) noTone(BUZZER_PIN);
  sonPot = -100;               // LED pota gore yeniden yazilsin
  t_ekran = 0;
}

// 1 Ocak 00:00'da bir kez baslar; non-blocking melodi. Gaz alarmi sovu keser.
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
  simdi = millis();            // komutla baslatildiysa loop'taki zaman eski olabilir (tasma olmasin)
  if (gazAlarm || simdi - t_sov >= SOV_SURE) { sovBitir(); return; }
  if (simdi - t_nota >= notaSure) {
    t_nota += notaSure;       // gecikme birikmesin, sarkinin sonu kesilmesin
    if (notaNo >= NOTA_SAYISI) { notaNo = 0; notaSure = 800; noTone(BUZZER_PIN); return; }
    tone(BUZZER_PIN, NOTA[notaNo][0], NOTA[notaNo][1] * 9 / 10);
    notaSure = NOTA[notaNo][1];
    notaNo++;
  }
}

// ---------------- Ekran ----------------
void ekranGuncelle() {
  isikAyarla();      // alarmda isik hemen acilir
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
      // test (yilbasi komutu) yil icinde yapilirsa gelen yili yaz
      snprintf(yil, sizeof yil, "      %d", z.tm_year + 1900 + (z.tm_mon > 0 ? 1 : 0));
    }
    lcdYaz(0, "  MUTLU YILLAR");
    lcdYaz(1, String(yil));
    return;
  }
  char line0[17], line1[17];
  const char* wifiKar = wifiAcik ? "ON" : "OFF";   // internet durumu
  if (saatHazir()) {
    time_t t = time(nullptr);
    struct tm z;
    localtime_r(&t, &z);
    snprintf(line0, sizeof line0, "%02d:%02d %02d/%02d %s", z.tm_hour, z.tm_min, z.tm_mday, z.tm_mon + 1, wifiKar);
  } else {
    snprintf(line0, sizeof line0, "--:-- --/-- %s", wifiKar);
  }
  if (saatHazir()) {          // 31 Aralik: ust satirda geri sayim
    time_t t = time(nullptr);
    struct tm z;
    localtime_r(&t, &z);
    if (z.tm_mon == 11 && z.tm_mday == 31) {
      long kalan = 86400L - (z.tm_hour * 3600L + z.tm_min * 60L + z.tm_sec);
      snprintf(line0, sizeof line0, "YilBasi %02d:%02d:%02d", (int)(kalan / 3600), (int)(kalan / 60 % 60), (int)(kalan % 60));
    }
  }
  // E = ESP-01'e ACK alindi, ! = son paket ulasmadi, - = ESP-01 ayarsiz/henuz yok
  char esp = (sonDurum == 1 ? 'E' : (sonDurum == 2 ? '!' : '-'));
  char sic[12], nm[8];
  if (dhtTaze()) { snprintf(sic, sizeof sic, "%.1fC", sicaklik); snprintf(nm, sizeof nm, "%d%%", (int)nem); }
  else        { snprintf(sic, sizeof sic, "--.-C"); snprintf(nm, sizeof nm, "--%%"); }
  snprintf(line1, sizeof line1, " %s %s", sic, nm);
  String s1 = String(line1);
  while (s1.length() < 15) s1 += " ";
  s1 = s1.substring(0, 15) + String(esp);
  lcdYaz(0, String(line0));
  lcdYaz(1, s1);
}

// ---------------- Gaz sensoru ----------------
// MQ okuma + isinma + debounce + buzzer. OTA indirmesi sirasinda da cagrilir.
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
    if (!gazAlarm && tetikSayac >= 2)      gazAlarm = true;    // ~0.5 sn
    else if (gazAlarm && temizSayac >= 8)  gazAlarm = false;   // ~2 sn

    if (gazAlarm != eski) {
      alarmAdim = 0;
      t_buz = simdi - BUZ_SURE;      // ilk bip hemen calsin
      sonPot = -100;                 // alarm bitince LED pota gore yeniden yazilsin
      if (!gazAlarm) noTone(BUZZER_PIN);
      DBG("[GAZ] alarm %s\n", gazAlarm ? "BASLADI" : "bitti");
      ekranGuncelle();
      gonderIstek(gazAlarm ? 1 : 0);          // durum degisimini hemen ESP-01'e bildir
      t_periyodik = simdi;
    }
  }
  alarmBuzzer(simdi);
}

// ---------------- internet OTA ----------------
// json: {"version": 2, "url": "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/portakal_nodemcu.bin"}
void otaIlerleme(int cur, int total) {
  static int sonYuzde = -1;
  gazIsle(millis());                      // indirme sirasinda da gaz izle
  if (gazAlarm) {                         // alarm: guncellemeyi birak (flash'a islenmeden yeniden baslat)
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
  if (sovAktif) return;   // sov sirasinda guncelleme yapma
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
  // Basarili olursa cihaz zaten yeniden baslar; buraya sadece hata durumunda gelinir.
  if (r == HTTP_UPDATE_FAILED) DBG("[OTA] HATA (%d): %s\n", ESPhttpUpdate.getLastError(), ESPhttpUpdate.getLastErrorString().c_str());
  else DBG("[OTA] guncelleme yok\n");
  lcdYaz(0, r == HTTP_UPDATE_FAILED ? "Guncelleme HATA" : "Guncelleme yok");
  t_lcdKontrol = millis();
  sonPot = -100;                           // LED pota gore yeniden yazilsin
  t_ekran = 0;                             // ekran hemen yenilensin
}

void yardim() {
  Serial.println(F("Komutlar: yardim | durum | mac | ekran | yilbasi | ssid <ad> | sifre <sifre> | kaydet | ota | gaztest | sifirla"));
}

void durum() {
  Serial.printf("Surum       : %d\n", FW_VERSION);
  Serial.printf("WiFi adi    : %s\n", cfg.ssid[0] ? cfg.ssid : "(yok)");
  Serial.printf("WiFi sifre  : %s\n", cfg.pass[0] ? "ayarli" : "(yok)");
  Serial.printf("WiFi        : %s", wifiAcik ? "bagli" : "BAGLI DEGIL");
  if (wifiAcik) Serial.printf("  IP %s  RSSI %d  kanal %d", WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  Serial.println();
  Serial.println("ESP-01 yolu  : KABLO (D3 TX, D4 RX)");
  Serial.printf("Kablo rx     : bayt %lu satir %lu ack_ok %lu ack_kotu %lu\n", kBayt, kSatir, kAckOk, kAckKotu);
  Serial.printf("ESP-01 durum : %s\n",
                sonDurum == 1 ? "ACK alindi" : (sonDurum == 2 ? "ULASMADI" : "henuz paket yok"));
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
    Serial.println("Sahte gaz alarmi 8 sn (ekran, buzzer, LED ve ESP-01 yolu denenir)");
  } else if (k == "sifirla") {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = CFG_MAGIC;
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
    else if (satir.length() < 120) satir += c;
  }
}

// ---------------- WiFi ----------------
void wifiBaslat() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);   // yeniden baglanmayi biz yonetiyoruz (ustel geri cekilme)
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
      configTime(3 * 3600, 0, "pool.ntp.org", "time.google.com", "time.windows.com");   // TR = UTC+3
      DBG("[WiFi] baglandi: IP %s kanal %d RSSI %d\n", WiFi.localIP().toString().c_str(), WiFi.channel(), WiFi.RSSI());
      if (gazAlarm) gonderIstek(1);          // alarm surerken baglandiysa hemen bildir
    } else {
      DBG("[WiFi] baglanti koptu\n");
      t_wifiDene = simdi;
      wifiBackoff = 10000;
    }
    ekranGuncelle();
  }
  if (!bagli && cfgVar && simdi - t_wifiDene >= wifiBackoff) {
    t_wifiDene = simdi;
    wifiBackoff = (wifiBackoff * 2 > 60000UL) ? 60000UL : wifiBackoff * 2;   // en fazla 60 sn
    DBG("[WiFi] yeniden deneniyor (sonraki deneme %lu sn sonra)\n", wifiBackoff / 1000);
    WiFi.disconnect();
    WiFi.begin(cfg.ssid, cfg.pass);
  }
}

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.printf("\n\n== PORTAKAL v3  fw %d ==\n", FW_VERSION);
  pinMode(MQ_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  noTone(BUZZER_PIN);
  pinMode(LED_PIN, OUTPUT);
  analogWriteRange(1023);    // 0-1023
  analogWriteFreq(1000);     // MOSFET modulundeki PC817 yavas: 1 kHz'in ustune cikma
  analogWrite(LED_PIN, 0);

  isinmaBitti = (ESP.getResetInfoPtr()->reason == REASON_SOFT_RESTART);   // sensor zaten sicak (ornegin OTA sonrasi)
  cfgYukle();
  delay(500);               // LCD modulu guc oturup hazir olsun (ekran testinde de boyleydi)
  lcdBaslat();
  dht.begin();
  kablo.begin(KABLO_BAUD, SWSERIAL_8N1, KABLO_RX, KABLO_TX, false, 128);   // 128 bayt alma tamponu

  lcdYaz(0, "v" SURUM_AD " Yilbasi");
  lcdYaz(1, "fw " + String(FW_VERSION));
  bipBasari();
  delay(1200);
  lcd->clear();

  wifiBaslat();
  t_lcdReinit = t_lcdKontrol = millis();
  t_periyodik = millis() - PERIYODIK_MS + 15000;   // ilk periyodik paket ~15 sn sonra
  t_ota = millis();
  yardim();
}

void loop() {
  unsigned long simdi = millis();
  seriOku();
  kabloOku();
  wifiIsle(simdi);

  // Gaz sensoru + buzzer
  gazIsle(simdi);

  sovIsle(simdi);

  // Pot -> LED (alarmda LED yanip soner, sovda yumusak nefes alir)
  if (simdi - t_pot >= POT_SURE) {
    t_pot = simdi;
    if (gazAlarm) {
      analogWrite(LED_PIN, ((simdi / 250) % 2) ? 1023 : 0);
    } else if (sovAktif) {
      unsigned long f = millis() % LED_NEFES_MS, yari = LED_NEFES_MS / 2;
      long v = (long)((f < yari ? f : LED_NEFES_MS - f) * 1023UL / yari);   // ucgen dalga
      analogWrite(LED_PIN, (int)(v * v / 1023));
    } else {
      potFiltre += (analogRead(POT_PIN) - potFiltre) * 0.35f;
      int p = (int)(potFiltre + 0.5f);
      if (p <= POT_OLU_BOLGE)              p = 0;
      else if (p >= 1023 - POT_OLU_BOLGE)  p = 1023;
      else p = map(p, POT_OLU_BOLGE, 1023 - POT_OLU_BOLGE, 0, 1023);

      if (p != sonPot && (abs(p - sonPot) > 3 || p == 0 || p == 1023)) {
        sonPot = p;
        int parlak = (int)(((long)p * p) / 1023);   // gamma ~2.0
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

  // ESP-01'e periyodik paket + tekrar mantigi
  if (simdi - t_periyodik >= PERIYODIK_MS) {
    t_periyodik = simdi;
    gonderIstek(0);
  }
  gonderIsle(simdi);
  // LCD saglik kontrolu: yanit yoksa hemen, yoksa 3 dk'da bir reinit
  if (simdi - t_lcdKontrol >= LCD_KONTROL_SURE) {
    t_lcdKontrol = simdi;
    lcdSaglam = lcdVarMi();
    if (!lcdSaglam) {
      lcdAdres = (lcdAdres == 0x27) ? 0x3F : 0x27;     // adres degismis olabilir, ikisini de dene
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
