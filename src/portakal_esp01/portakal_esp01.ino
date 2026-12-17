/*
 * PORTAKAL - ESP-01 gateway
 *
 * Gorevi:
 *   1) NodeMCU'dan ESP-NOW ile gelen paketleri alir (NodeMCU koduyla AYNI Paket yapisi) ve Seri'ye yazar.
 *   2) WiFi'ye baglanir (ESP-NOW icin NodeMCU ile ayni router kanali sart).
 *   3) INTERNETTEN KENDINI GUNCELLER (OTA): GitHub'daki json'da yeni surum varsa .bin'i indirir.
 *
 * Bu surumde Firebase'e yazma YOK (sonraki adim). Once alim + OTA dogrulanir.
 *
 * ILK YUKLEME kabloyla yapilir (GPIO0 -> GND). Sonraki guncellemeler internetten gelir.
 *
 * Arduino IDE:
 *   Kart: "Generic ESP8266 Module"
 *   Flash Size: "1MB (FS:none OTA:~502KB)"   <- OTA icin sart. 512KB'lik ESP-01'de OTA calismaz,
 *                                               sadece kabloyla yuklenir (kod bunu kendisi algilar).
 *   Flash Mode: DOUT
 * Ek kutuphane gerekmez (hepsi esp8266 cekirdeginde).
 *
 * WiFi bilgileri KODDA DEGIL, cihazin flash'inda saklanir. Seri Monitor (9600, Newline):
 *   yardim                      komutlari listeler
 *   ssid <wifi adi>             ornek: ssid EvWifi
 *   sifre <wifi sifresi>
 *   nodemcu AA:BB:CC:DD:EE:FF   (onerilir) sadece bu MAC'ten gelen paketleri kabul et
 *   kaydet                      ayarlari yazar ve yeniden baslatir
 *   goster | mac | ota | sifirla
 *
 * OTA yayinlama:
 *   1) FW_VERSION'i artir, Arduino IDE > Sketch > "Export Compiled Binary".
 *   2) Cikan .bin'i repoda firmware/portakal_esp01.bin olarak yukle.
 *   3) firmware/portakal_esp01.json icindeki "version"i artirip push'la.
 *   Cihaz en gec 30 dk icinde bulur; Seri'ye `ota` yazarsan hemen kontrol eder.
 * .bin'in icinde WiFi sifresi vb. gizli bilgi YOKTUR (repo public).
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266httpUpdate.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <espnow.h>

// ======================= AYARLAR =======================
#ifndef FW_VERSION
#define FW_VERSION      1     // GitHub Actions derlerken -DFW_VERSION=<kosu no> verir; elle derlersen burayi artir
#endif
#define OTA_JSON_URL    "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/portakal_esp01.json"
#define OTA_URL_ONEKI   "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/"   // baska yerden indirmeyi engeller
#define AUTO_OTA        1     // 0 = sadece `ota` komutuyla
#define SERI_BAUD       9600  // NodeMCU ile KABLO hatti (RX/TX) ve Seri Monitor ayni hizda: 9600. NodeMCU'daki KABLO_BAUD ile ayni olmali.
#define LED_PIN         2     // ESP-01S mavi LED (GPIO2, LOW = yanik). Siyah ESP-01'de LED yok, zararsiz.

const unsigned long OTA_ILK_MS     = 45UL * 1000;          // acilistan ~45 sn sonra ilk kontrol
const unsigned long OTA_ARALIK_MS  = 30UL * 60 * 1000;     // sonra 30 dk'da bir
const unsigned long DURUM_MS       = 10UL * 1000;          // seri durum satiri
const unsigned long WIFI_RESTART_MS = 5UL * 60 * 1000;     // 5 dk WiFi yoksa yeniden baslat
// =======================================================

// NodeMCU firmware'indeki yapiyla BIREBIR ayni olmali (17 bayt)
struct __attribute__((packed)) Paket {
  uint8_t  surum;
  uint8_t  tur;        // 0 = periyodik, 1 = gaz alarmi
  float    sicaklik;   // -999 = DHT gecersiz
  float    nem;        // -999 = DHT gecersiz
  uint8_t  gaz;        // 1 = gaz var
  uint32_t calisma;    // NodeMCU calisma suresi (sn)
  uint16_t sayac;
};

// ---------- cihazin flash'inda saklanan ayarlar ----------
struct Cfg {
  uint32_t magic;
  char     ssid[33];
  char     pass[64];
  uint8_t  nodeMacVar;
  uint8_t  nodeMac[6];
};
const uint32_t CFG_MAGIC = 0x504F5254;   // "PORT"
Cfg cfg;
bool cfgVar = false;

// ---------- durum ----------
// Halka tampon: loop bloke olsa bile (WiFi bekleme, OTA json) paketler ezilmez
struct Kayit { Paket p; uint8_t mac[6]; };
const uint8_t KUYRUK = 8;
Kayit kuyruk[KUYRUK];
volatile uint8_t  qYaz = 0, qOku = 0;
volatile uint32_t sonPaketMs = 0;
volatile uint32_t sonGazMs = 0;       // en son gaz=1 paketinin zamani (0 = hic gelmedi)
volatile uint32_t toplamPaket = 0;
volatile uint32_t reddedilen = 0;
volatile uint32_t kabloPaket = 0, kabloBozuk = 0;   // kablo hattindan gelen gecerli / bozuk cerceve

bool otaMumkun = false;
bool espnowAcik = false;
unsigned long tDurum = 0, tOta = 0, ledSondurMs = 0, wifiYokBaslangic = 0;
bool otaIlkYapildi = false;
bool otaIstek = false;
String satir;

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

void ledYak(unsigned ms) {
  digitalWrite(LED_PIN, LOW);
  ledSondurMs = millis() + ms;
}

// ---------- ayarlar ----------
void cfgYukle() {
  EEPROM.begin(sizeof(Cfg));
  EEPROM.get(0, cfg);
  cfgVar = (cfg.magic == CFG_MAGIC) && cfg.ssid[0] != 0;
  if (cfg.magic != CFG_MAGIC) { memset(&cfg, 0, sizeof cfg); cfg.magic = CFG_MAGIC; }
  cfg.ssid[sizeof cfg.ssid - 1] = 0;
  cfg.pass[sizeof cfg.pass - 1] = 0;
}

void cfgKaydet() {
  cfg.magic = CFG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

void yardim() {
  Serial.println(F("Komutlar: yardim | goster | mac | ssid <ad> | sifre <sifre> | nodemcu <MAC> | kaydet | ota | sifirla"));
}

void goster() {
  Serial.printf("Surum        : %d\n", FW_VERSION);
  Serial.printf("WiFi adi     : %s\n", cfg.ssid[0] ? cfg.ssid : "(yok)");
  Serial.printf("WiFi sifre   : %s\n", cfg.pass[0] ? "ayarli" : "(yok)");
  Serial.printf("NodeMCU MAC  : %s\n", cfg.nodeMacVar ? macStr(cfg.nodeMac).c_str() : "(ayarsiz: her MAC kabul edilir)");
  Serial.printf("Kendi MAC    : %s\n", WiFi.macAddress().c_str());
  Serial.printf("Flash        : gercek %u KB, ayarli %u KB, OTA %s\n",
                ESP.getFlashChipRealSize() / 1024, ESP.getFlashChipSize() / 1024, otaMumkun ? "VAR" : "YOK");
  Serial.printf("Bos heap     : %u bayt\n", ESP.getFreeHeap());
  Serial.printf("WiFi         : %s, kanal %d, RSSI %d\n", WiFi.status() == WL_CONNECTED ? "bagli" : "YOK", WiFi.channel(), WiFi.RSSI());
  Serial.printf("KABLO         : paket %u, bozuk %u, baud %d\n", (unsigned)kabloPaket, (unsigned)kabloBozuk, SERI_BAUD);
  Serial.printf("ESP-NOW      : %s, alinan paket %u, reddedilen %u\n", espnowAcik ? "acik" : "KAPALI", (unsigned)toplamPaket, (unsigned)reddedilen);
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
  else if (k == "goster") goster();
  else if (k == "mac") Serial.println(WiFi.macAddress());
  else if (k == "ssid") {
    if (!arg.length() || arg.length() > 32) { Serial.println("HATA: ssid 1-32 karakter"); return; }
    strlcpy(cfg.ssid, arg.c_str(), sizeof cfg.ssid);
    Serial.println("tamam, 'kaydet' yazmayi unutma");
  } else if (k == "sifre") {
    if (arg.length() > 63) { Serial.println("HATA: sifre en fazla 63 karakter"); return; }
    strlcpy(cfg.pass, arg.c_str(), sizeof cfg.pass);
    Serial.println("tamam, 'kaydet' yazmayi unutma");
  } else if (k == "nodemcu") {
    if (arg == "-" || arg == "yok") { cfg.nodeMacVar = 0; Serial.println("MAC filtresi kapatildi"); return; }
    if (!macOku(arg, cfg.nodeMac)) { Serial.println("HATA: bicim AA:BB:CC:DD:EE:FF"); return; }
    cfg.nodeMacVar = 1;
    Serial.println("tamam, 'kaydet' yazmayi unutma");
  } else if (k == "kaydet") {
    cfgKaydet();
    Serial.println("Kaydedildi, yeniden baslatiliyor...");
    delay(300);
    ESP.restart();
  } else if (k == "ota") {
    otaIstek = true;
    Serial.println("[OTA] simdi kontrol edilecek");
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
    if (c == '\n') { int pi = satir.indexOf("$P,"); if (pi >= 0) kabloPaketiIsle(satir.substring(pi)); else komut(satir); satir = ""; }
    else if (satir.length() < 120) satir += c;
  }
}

// ---------- ESP-NOW ----------
// SDK gorevinde calisir: sadece kopyala, agir is yapma.
void kuyrukEkle(const Paket& p, const uint8_t* mac) {
  uint8_t sonraki = (qYaz + 1) % KUYRUK;
  if (sonraki == qOku) qOku = (qOku + 1) % KUYRUK;   // dolduysa en eskiyi at
  kuyruk[qYaz].p = p;
  memcpy(kuyruk[qYaz].mac, mac, 6);
  qYaz = sonraki;
  sonPaketMs = millis();
  if (p.gaz) sonGazMs = millis() ? millis() : 1;
  toplamPaket++;
}

void onRecv(uint8_t* mac, uint8_t* data, uint8_t len) {
  if (len != sizeof(Paket)) { reddedilen++; return; }
  if (cfg.nodeMacVar && memcmp(mac, cfg.nodeMac, 6) != 0) { reddedilen++; return; }
  Paket p;
  memcpy(&p, data, sizeof p);
  if (p.surum != 1 || p.tur > 1) { reddedilen++; return; }
  kuyrukEkle(p, mac);
}

// ---------- KABLO (NodeMCU'dan seri hat) ----------
// Cerceve:  $P,tur,sic*10,nem*10,gaz,calisma,sayac*HH     (HH = '$' ile '*' arasinin XOR'u, 16'lik)
// Onay:     $A,sayac*HH  (paket kuyruga alinir alinmaz; internet yuklemesini beklemez)
uint16_t sonKabloSayac = 0;
unsigned long sonKabloMs = 0;
bool kabloVarMi = false;

uint8_t xorSum(const char* b, int n) { uint8_t x = 0; for (int i = 0; i < n; i++) x ^= (uint8_t)b[i]; return x; }

void kabloOnay(unsigned int sayac) {
  char b[24];
  int n = snprintf(b, sizeof b, "A,%u", sayac);
  Serial.printf("$%s*%02X\n", b, xorSum(b, n));
}

void kabloPaketiIsle(const String& s) {
  int y = s.indexOf('*');
  if (y < 0 || (int)s.length() < y + 3) { kabloBozuk++; return; }
  unsigned int hh = 0;
  if (sscanf(s.c_str() + y + 1, "%x", &hh) != 1 || xorSum(s.c_str() + 1, y - 1) != (uint8_t)hh) { kabloBozuk++; return; }
  unsigned int tur, gaz, sayac; int s10, n10; unsigned long calisma;
  if (sscanf(s.c_str() + 3, "%u,%d,%d,%u,%lu,%u", &tur, &s10, &n10, &gaz, &calisma, &sayac) != 6) { kabloBozuk++; return; }
  if (tur > 1 || gaz > 1 || sayac > 65535) { kabloBozuk++; return; }
  kabloVarMi = true;
  kabloOnay(sayac);                                                    // once onayla (tekrar gelen paketi de)
  unsigned long simdi = millis();
  if (kabloPaket && sayac == sonKabloSayac && simdi - sonKabloMs < 30000UL) return;   // NodeMCU'nun tekrari: ikinci kez isleme
  sonKabloSayac = sayac; sonKabloMs = simdi;
  Paket p;
  p.surum = 1; p.tur = (uint8_t)tur;
  p.sicaklik = (s10 <= -9000) ? -999.0f : s10 / 10.0f;
  p.nem      = (n10 <= -9000) ? -999.0f : n10 / 10.0f;
  p.gaz = (uint8_t)gaz; p.calisma = (uint32_t)calisma; p.sayac = (uint16_t)sayac;
  static const uint8_t kabloMac[6] = {0, 0, 0, 0, 0, 0};
  kuyrukEkle(p, kabloMac);
  kabloPaket++;
}

// NodeMCU her 60 sn paket yollar. Uzun sure hic paket gelmezse (ornegin guncelleme sonrasi radyo takilirsa)
// once ESP-NOW'u yeniden kur, hala yoksa kendini yeniden baslat. Kutuya erisim olmadigi icin kendi kendini toparlar.
const unsigned long SESSIZ_YENILE_MS  = 10UL * 60 * 1000;
const unsigned long SESSIZ_RESTART_MS = 30UL * 60 * 1000;
unsigned long tYenile = 0;

bool espnowBaslat() {
  if (esp_now_init() != 0) { espnowAcik = false; return false; }
  esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
  esp_now_register_recv_cb(onRecv);
  espnowAcik = true;
  return true;
}

void otaKontrolIc();
// HTTPS kontrolunden sonra ESP-NOW radyosu bozulabiliyor: her kontrolden sonra yeniden kur.
void otaKontrol() {
  otaKontrolIc();
  if (espnowAcik) { esp_now_deinit(); espnowAcik = false; }
  if (!espnowBaslat()) Serial.println(F("[ESP-NOW] yeniden baslatilamadi"));
  else Serial.println(F("[ESP-NOW] OTA kontrolu sonrasi yeniden kuruldu"));
}

void paketYaz() {
  Paket p;
  uint8_t mac[6];
  memcpy(&p, (const void*)&kuyruk[qOku].p, sizeof p);
  memcpy(mac, (const void*)kuyruk[qOku].mac, 6);
  qOku = (qOku + 1) % KUYRUK;

  String t = (p.sicaklik < -900) ? String("yok") : String(p.sicaklik, 1) + "C";
  String n = (p.nem < -900) ? String("yok") : String(p.nem, 0) + "%";
  if (p.gaz) Serial.println(F("!!! GAZ ALARMI !!!"));
  else if (p.tur == 0 && sonGazMs) Serial.println(F("[gaz yok]"));
  Serial.printf("[PAKET #%u] tur=%u  T=%s  Nem=%s  Gaz=%u  calisma=%us  kaynak=%s\n",
                p.sayac, p.tur, t.c_str(), n.c_str(), p.gaz, (unsigned)p.calisma, macStr(mac).c_str());
  ledYak(80);
}

// ---------- internet OTA ----------
// json ornegi: {"version": 2, "url": "https://raw.githubusercontent.com/ahmet-kaan5565/dashboar/main/firmware/portakal_esp01.bin"}
// NOT: GitHub icin TLS sertifikasi DOGRULANMIYOR (ESP-01'de RAM dar). Koruma: sadece sabit GitHub adresinden
// indirir + surum numarasi. Ileride imzali firmware / sertifika sabitleme eklenebilir.
void otaKontrolIc() {
  if (!otaMumkun) { Serial.println(F("[OTA] atlandi: flash 1MB degil ya da IDE'de 1MB OTA secilmemis")); return; }
  if (WiFi.status() != WL_CONNECTED) { Serial.println(F("[OTA] WiFi yok")); return; }
  if (sonGazMs && millis() - sonGazMs < 10UL * 60 * 1000) { Serial.println(F("[OTA] yakin zamanda gaz alarmi var, ertelendi")); return; }
  if (ESP.getFreeHeap() < 20000) { Serial.printf("[OTA] heap az (%u), atlandi\n", ESP.getFreeHeap()); return; }

  String json;
  {
    BearSSL::WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, String(OTA_JSON_URL) + "?t=" + millis())) { Serial.println(F("[OTA] baglanti kurulamadi")); return; }
    http.useHTTP10(true);
    http.setTimeout(10000);
    int code = http.GET();
    if (code == 200) json = http.getString();
    http.end();
    if (code != 200) { Serial.printf("[OTA] json hata %d\n", code); return; }
  }

  int vi = json.indexOf("\"version\"");
  int ui = json.indexOf("\"url\"");
  if (vi < 0 || ui < 0) { Serial.println(F("[OTA] json bozuk")); return; }
  int uzakSurum = json.substring(json.indexOf(':', vi) + 1).toInt();
  int q1 = json.indexOf('"', json.indexOf(':', ui) + 1);
  int q2 = (q1 < 0) ? -1 : json.indexOf('"', q1 + 1);
  if (q1 < 0 || q2 < 0) { Serial.println(F("[OTA] json url bozuk")); return; }
  String binUrl = json.substring(q1 + 1, q2);
  if (!binUrl.startsWith(OTA_URL_ONEKI)) { Serial.println(F("[OTA] url izinli degil")); return; }

  Serial.printf("[OTA] mevcut=%d uzak=%d\n", FW_VERSION, uzakSurum);
  if (uzakSurum <= FW_VERSION) return;

  Serial.println("[OTA] yeni surum indiriliyor: " + binUrl);
  if (espnowAcik) { esp_now_deinit(); espnowAcik = false; }   // RAM bosalt

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  ESPhttpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return r = ESPhttpUpdate.update(client, binUrl);
  // Basarili olursa cihaz zaten yeniden baslar; buraya sadece hata durumunda gelinir.
  if (r == HTTP_UPDATE_FAILED)
    Serial.printf("[OTA] HATA (%d): %s\n", ESPhttpUpdate.getLastError(), ESPhttpUpdate.getLastErrorString().c_str());
  else
    Serial.println(F("[OTA] guncelleme yok"));
  if (!espnowBaslat()) Serial.println(F("[ESP-NOW] yeniden baslatilamadi"));
}

// ---------- WiFi ----------
void wifiBaslat() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // alici radyo hep acik, ESP-NOW paketleri kacmasin
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.ssid, cfg.pass);
  Serial.print("[WiFi] baglaniyor");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(300);
    Serial.print(".");
    seriOku();
  }
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("\n[WiFi] IP: %s  RSSI: %d dBm  KANAL: %d  (NodeMCU ayni kanalda olmali)\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  else
    Serial.println(F("\n[WiFi] baglanamadi, loop'ta denemeye devam"));
}

void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  Serial.begin(SERI_BAUD);
  delay(200);
  Serial.printf("\n\n== PORTAKAL ESP-01 gateway  fw v%d ==\n", FW_VERSION);
  Serial.printf("Acilis nedeni: %s\n", ESP.getResetReason().c_str());

  otaMumkun = (ESP.getFlashChipRealSize() >= 1048576) && (ESP.getFlashChipSize() >= 1048576);
  cfgYukle();

  if (!cfgVar) {
    Serial.println(F("WiFi ayari yok. Seri'den gir: ssid <ad>, sifre <sifre>, kaydet"));
    yardim();
    WiFi.mode(WIFI_STA);
    return;   // ayar girilene kadar loop sadece seri komut okur
  }

  wifiBaslat();
  if (!espnowBaslat()) Serial.println(F("[ESP-NOW] baslatilamadi!"));
  else Serial.printf("[ESP-NOW] hazir. Kendi MAC: %s\n", WiFi.macAddress().c_str());
  if (!cfg.nodeMacVar) Serial.println(F("[UYARI] NodeMCU MAC'i ayarlanmamis, her cihazdan paket kabul edilir ('nodemcu <MAC>')."));
  if (!otaMumkun) Serial.println(F("[UYARI] Flash 1MB degil: OTA kapali, sadece kabloyla yuklenir."));
  goster();
  tOta = millis();
  tDurum = millis();
}

void loop() {
  seriOku();
  unsigned long now = millis();

  if (ledSondurMs && now > ledSondurMs) { digitalWrite(LED_PIN, HIGH); ledSondurMs = 0; }

  if (!cfgVar) { delay(10); return; }

  while (qOku != qYaz) paketYaz();

  // WiFi koptuysa uzun sure bekleme, yeniden baslat
  if (WiFi.status() != WL_CONNECTED) {
    if (!wifiYokBaslangic) wifiYokBaslangic = now;
    if (now - wifiYokBaslangic > WIFI_RESTART_MS) { Serial.println(F("[WiFi] 5 dk yok, yeniden baslatiliyor")); delay(200); ESP.restart(); }
  } else {
    wifiYokBaslangic = 0;
  }

  // NodeMCU'dan uzun suredir paket gelmiyorsa radyoyu toparla
  if (false && cfg.nodeMacVar && WiFi.status() == WL_CONNECTED) {   // ESP-NOW sessizlik bekcisi: kablo yolunda kapali
    unsigned long ref = toplamPaket ? sonPaketMs : 0;
    unsigned long sessiz = now - ref;
    if (sessiz > SESSIZ_RESTART_MS) {
      Serial.println(F("[ESP-NOW] 30 dk paket yok, yeniden baslatiliyor")); delay(200); ESP.restart();
    } else if (sessiz > SESSIZ_YENILE_MS && now - tYenile > SESSIZ_YENILE_MS) {
      tYenile = now;
      Serial.println(F("[ESP-NOW] 10 dk paket yok, ESP-NOW yeniden kuruluyor"));
      esp_now_deinit();
      if (!espnowBaslat()) Serial.println(F("[ESP-NOW] baslatilamadi!"));
    }
  }

  // OTA zamanlama
  if (otaIstek) {
    otaIstek = false;
    tOta = now;
    otaIlkYapildi = true;
    otaKontrol();
  } else if (AUTO_OTA && now - tOta > (otaIlkYapildi ? OTA_ARALIK_MS : OTA_ILK_MS)) {
    tOta = now;
    otaIlkYapildi = true;
    otaKontrol();
  }

  // durum satiri
  if (now - tDurum > DURUM_MS) {
    tDurum = now;
    String yas = toplamPaket ? String((now - sonPaketMs) / 1000) + " sn once" : String("hic paket yok");
    Serial.printf("[DURUM] WiFi=%s RSSI=%d kanal=%d heap=%u paket=%u red=%u son=%s\n",
                  WiFi.status() == WL_CONNECTED ? "ok" : "YOK", WiFi.RSSI(), WiFi.channel(),
                  ESP.getFreeHeap(), (unsigned)toplamPaket, (unsigned)reddedilen, yas.c_str());
  }
  delay(2);
}
