// Central NFC de Filamentos
//
// Fluxo:
//   1. Encoste a tag do rolo no leitor (em cima da balanca).
//   2. Tag conhecida  -> mostra o rolo do Spoolman, o peso medido agora e permite
//                        salvar o peso e escolher em qual impressora/slot ele vai.
//      Tag nova/vazia -> escolha o filamento (cadastrado no Spoolman); a central cria
//                        o rolo no Spoolman com o peso da balanca e grava a tag
//                        no formato OpenSpool (lida pela U1/Bespok3d).
//
// O Spoolman e a fonte da verdade. Cada rolo guarda o UID da tag no campo extra
// "nfc_uid" e a impressora/slot no campo "location" (ex.: "H2S AMS A1", "U1 T2").
//
// Wi-Fi: na primeira vez a central cria a rede "Central-NFC". Conecte o celular nela,
// escolha o seu Wi-Fi e confira o endereco do Spoolman.
//
// GPIO1 (TX) e o SCK do HX711, por isso nao ha monitor serial neste firmware.

#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <Adafruit_PN532.h>
#include <HX711.h>

static const char *DEFAULT_SPOOLMAN = "http://192.168.31.87:7912";
static const char *AP_NAME = "Central-NFC";

// ---------- pinos fixos da CYD ----------
static const int TOUCH_CLK = 25, TOUCH_MISO = 39, TOUCH_MOSI = 32, TOUCH_CS = 33, TOUCH_IRQ = 36;

// ---------- cores ----------
static const uint16_t C_BG = 0x10A2;
static const uint16_t C_PANEL = 0x2124;
static const uint16_t C_LINE = 0x39C7;
static const uint16_t C_TEXT = 0xEF7D;
static const uint16_t C_MUTED = 0x9CF3;
static const uint16_t C_ACCENT = 0xFBC6;  // laranja
static const uint16_t C_OK = 0x3E89;
static const uint16_t C_BAD = 0xF208;

TFT_eSPI tft;
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(TOUCH_CS, TOUCH_IRQ);
Adafruit_PN532 nfc(255, 255, &Wire);
HX711 scale;
Preferences prefs;

// ---------- locais (impressora/slot) ----------
struct Place { const char *label; const char *location; };
const Place PLACES[] = {
  {"U1 1", "U1 T1"}, {"U1 2", "U1 T2"}, {"U1 3", "U1 T3"}, {"U1 4", "U1 T4"},
  {"AMS A1", "H2S AMS A1"}, {"AMS A2", "H2S AMS A2"}, {"AMS A3", "H2S AMS A3"}, {"AMS A4", "H2S AMS A4"},
  {"H2S ext", "H2S Externo"}, {"Estoque", "Estoque"},
};
const int N_PLACES = sizeof(PLACES) / sizeof(PLACES[0]);

// ---------- estado ----------
enum Mode { M_HOME, M_SPOOL, M_PLACE, M_PICK, M_CONFIRM, M_SETTINGS, M_CAL1, M_CAL2, M_MSG };
Mode mode = M_HOME;

String spoolmanUrl;
bool nfcOk = false;
bool smOk = false;
uint32_t lastSmCheck = 0;

uint8_t curUid[10];
uint8_t curUidLen = 0;
String curUidHex;
uint32_t lastTagSeen = 0;
bool tagPresent = false;

struct Spool {
  int id = 0;
  String vendor, name, material, color, location;
  float remaining = NAN, tare = 0;
} spool;

struct Fil { int id; String vendor, name, material, color; float tare; };
static const int MAX_FIL = 48;
Fil fils[MAX_FIL];
int nFils = 0, pickPage = 0, pickedFil = -1;

String msgTitle, msgText;
Mode msgBack = M_HOME;

// balanca
long rawBuf[8];
int rawCount = 0, rawIdx = 0;
long rawAvg = 0, offsetRaw = 0;
float factor = 0;
bool hxSeen = false;
uint32_t hxLastReady = 0;
int calRefGrams = 1000;
bool invertColors = true;

uint32_t lastTouch = 0, lastDraw = 0;
long lastShownGrams = LONG_MIN;

struct Button { int x, y, w, h; const char *label; };

// ======================================================================
// preferencias
// ======================================================================
void loadPrefs() {
  prefs.begin("central", true);
  factor = prefs.getFloat("factor", 0);
  offsetRaw = prefs.getLong("offset", 0);
  // tela ILI9341 desta CYD vem com cores invertidas: padrao = invertido (tema escuro)
  invertColors = prefs.getBool("invert", true);
  spoolmanUrl = prefs.getString("spoolman", DEFAULT_SPOOLMAN);
  prefs.end();
}

void savePrefs() {
  prefs.begin("central", false);
  prefs.putFloat("factor", factor);
  prefs.putLong("offset", offsetRaw);
  prefs.putBool("invert", invertColors);
  prefs.putString("spoolman", spoolmanUrl);
  prefs.end();
}

// ======================================================================
// balanca
// ======================================================================
void pollScale() {
  if (!scale.is_ready()) return;
  long v = scale.read();
  hxSeen = true;
  hxLastReady = millis();
  rawBuf[rawIdx] = v;
  rawIdx = (rawIdx + 1) % 8;
  if (rawCount < 8) rawCount++;
  long long sum = 0;
  for (int i = 0; i < rawCount; i++) sum += rawBuf[i];
  rawAvg = (long)(sum / rawCount);
}

bool scaleAlive() { return hxSeen && millis() - hxLastReady < 2000; }
bool scaleReady() { return scaleAlive() && factor != 0; }
float grams() { return factor == 0 ? NAN : (rawAvg - offsetRaw) / factor; }
float filamentGrams(float tare) { return max(0.0f, grams() - tare); }

// ======================================================================
// desenho
// ======================================================================
void drawButton(const Button &b, bool accent = false, uint16_t fill = 0) {
  uint16_t bg = fill ? fill : (accent ? C_ACCENT : C_PANEL);
  tft.fillRoundRect(b.x, b.y, b.w, b.h, 8, bg);
  tft.drawRoundRect(b.x, b.y, b.w, b.h, 8, accent ? C_ACCENT : C_LINE);
  tft.setTextColor(accent ? TFT_BLACK : C_TEXT);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(b.label, b.x + b.w / 2, b.y + b.h / 2 + 1, 2);
}

bool hit(const Button &b, int x, int y) { return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h; }

uint16_t hexTo565(const String &hex) {
  String h = hex;
  if (h.startsWith("#")) h = h.substring(1);
  if (h.length() < 6) return C_MUTED;
  long v = strtol(h.substring(0, 6).c_str(), nullptr, 16);
  return tft.color565((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

void dot(int x, int y, bool ok) { tft.fillCircle(x, y, 4, ok ? C_OK : C_BAD); }

void drawHeader(const char *title) {
  tft.fillRect(0, 0, 320, 28, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(title, 6, 6, 2);
  tft.setTextColor(C_MUTED, C_BG);
  tft.setTextDatum(TR_DATUM);
  tft.drawString("NFC", 196, 8, 1);
  dot(204, 11, nfcOk);
  tft.drawString("WiFi", 240, 8, 1);
  dot(248, 11, WiFi.status() == WL_CONNECTED);
  tft.drawString("Spoolman", 306, 8, 1);
  dot(313, 11, smOk);
  tft.drawFastHLine(0, 28, 320, C_LINE);
}

void clearBody() { tft.fillRect(0, 29, 320, 211, C_BG); }

String fit(const String &s, int maxChars) {
  return (int)s.length() <= maxChars ? s : s.substring(0, maxChars - 2) + "..";
}

// ======================================================================
// Spoolman (API REST)
// ======================================================================
String jsonStr(const String &s) {  // valor de campo extra do Spoolman = texto JSON
  String o = "\"";
  for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
  return o + "\"";
}

String unquote(const String &s) {
  if (s.length() >= 2 && s[0] == '"' && s[s.length() - 1] == '"') return s.substring(1, s.length() - 1);
  return s;
}

int httpCall(const char *method, const String &path, const String &body, JsonDocument *out,
             JsonDocument *filter = nullptr) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  HTTPClient http;
  http.setTimeout(6000);
  http.useHTTP10(true);  // sem "chunked": permite ler a resposta direto do stream
  if (!http.begin(spoolmanUrl + path)) return -1;
  if (body.length()) http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, body);
  if (out && code >= 200 && code < 300) {
    DeserializationError err = filter
      ? deserializeJson(*out, http.getStream(), DeserializationOption::Filter(*filter))
      : deserializeJson(*out, http.getStream());
    if (err) code = -2;
  }
  http.end();
  smOk = code > 0;
  return code;
}

void ensureFields() {
  httpCall("POST", "/api/v1/field/spool/nfc_uid", "{\"name\":\"Tag NFC\",\"field_type\":\"text\"}", nullptr);
}

void checkSpoolman() {
  int c = httpCall("GET", "/api/v1/health", "", nullptr);
  smOk = c >= 200 && c < 300;
  if (smOk) ensureFields();
}

float tareOf(JsonVariantConst sp) {
  if (!sp["spool_weight"].isNull()) return sp["spool_weight"].as<float>();
  if (!sp["filament"]["spool_weight"].isNull()) return sp["filament"]["spool_weight"].as<float>();
  if (!sp["filament"]["vendor"]["empty_spool_weight"].isNull()) return sp["filament"]["vendor"]["empty_spool_weight"].as<float>();
  return 0;
}

void fillSpool(JsonVariantConst sp) {
  spool.id = sp["id"] | 0;
  spool.vendor = (const char *)(sp["filament"]["vendor"]["name"] | "");
  spool.name = (const char *)(sp["filament"]["name"] | "");
  spool.material = (const char *)(sp["filament"]["material"] | "");
  spool.color = (const char *)(sp["filament"]["color_hex"] | "");
  spool.location = (const char *)(sp["location"] | "");
  spool.remaining = sp["remaining_weight"].isNull() ? NAN : sp["remaining_weight"].as<float>();
  spool.tare = tareOf(sp);
}

bool loadSpool(int id) {
  JsonDocument d;
  if (httpCall("GET", "/api/v1/spool/" + String(id), "", &d) != 200) return false;
  if (unquote(d["extra"]["nfc_uid"] | "") != curUidHex) return false;  // tag regravada em outro rolo
  fillSpool(d.as<JsonVariantConst>());
  return true;
}

// procura o rolo cujo campo extra nfc_uid e igual ao UID da tag
int findSpoolByUid(const String &uidHex) {
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["extra"]["nfc_uid"] = true;
  JsonDocument d;
  if (httpCall("GET", "/api/v1/spool", "", &d, &filter) != 200) return -1;
  for (JsonVariantConst s : d.as<JsonArrayConst>()) {
    if (unquote(s["extra"]["nfc_uid"] | "") == uidHex) return s["id"] | 0;
  }
  return 0;
}

bool loadFilaments() {
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["name"] = true;
  filter[0]["material"] = true;
  filter[0]["color_hex"] = true;
  filter[0]["spool_weight"] = true;
  filter[0]["vendor"]["name"] = true;
  filter[0]["vendor"]["empty_spool_weight"] = true;
  JsonDocument d;
  if (httpCall("GET", "/api/v1/filament", "", &d, &filter) != 200) return false;
  nFils = 0;
  for (JsonVariantConst f : d.as<JsonArrayConst>()) {
    if (nFils >= MAX_FIL) break;
    Fil &x = fils[nFils++];
    x.id = f["id"] | 0;
    x.vendor = (const char *)(f["vendor"]["name"] | "");
    x.name = (const char *)(f["name"] | "");
    x.material = (const char *)(f["material"] | "");
    x.color = (const char *)(f["color_hex"] | "");
    x.tare = !f["spool_weight"].isNull() ? f["spool_weight"].as<float>()
           : (f["vendor"]["empty_spool_weight"] | 0.0f);
  }
  return true;
}

bool patchSpool(int id, const String &body) {
  JsonDocument d;
  int c = httpCall("PATCH", "/api/v1/spool/" + String(id), body, &d);
  if (c != 200) return false;
  if (id == spool.id) fillSpool(d.as<JsonVariantConst>());
  return true;
}

// tira do slot qualquer outro rolo que estava nele (vai para "Estoque")
void vacate(const char *location) {
  if (!strcmp(location, "Estoque")) return;
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["location"] = true;
  JsonDocument d;
  if (httpCall("GET", "/api/v1/spool", "", &d, &filter) != 200) return;
  for (JsonVariantConst s : d.as<JsonArrayConst>()) {
    int id = s["id"] | 0;
    if (id != spool.id && String((const char *)(s["location"] | "")) == location)
      patchSpool(id, "{\"location\":\"Estoque\"}");
  }
}

int createSpool(const Fil &f, float remaining) {
  JsonDocument b;
  b["filament_id"] = f.id;
  b["remaining_weight"] = roundf(remaining);
  b["location"] = "Estoque";
  b["extra"]["nfc_uid"] = jsonStr(curUidHex);
  String body;
  serializeJson(b, body);
  JsonDocument d;
  int c = httpCall("POST", "/api/v1/spool", body, &d);
  if (c != 200 && c != 201) return 0;
  fillSpool(d.as<JsonVariantConst>());
  return spool.id;
}

// ======================================================================
// NFC (NTAG213/215/216, NDEF OpenSpool)
// ======================================================================
String uidHex(const uint8_t *uid, uint8_t len) {
  String s;
  for (uint8_t i = 0; i < len; i++) {
    if (uid[i] < 0x10) s += '0';
    s += String(uid[i], HEX);
  }
  s.toUpperCase();
  return s;
}

// le o JSON OpenSpool da tag (vazio se nao houver)
String readOpenSpool() {
  uint8_t cc[16];
  if (!nfc.ntag2xx_ReadPage(3, cc) || cc[0] != 0xE1) return "";
  int size = min(cc[2] * 8, 512);
  static uint8_t d[512];
  int n = 0;
  for (uint8_t page = 4; n + 4 <= size; page++) {
    uint8_t p[16];
    if (!nfc.ntag2xx_ReadPage(page, p)) break;
    memcpy(d + n, p, 4);
    n += 4;
    if (n >= 2 && d[0] == 0x03 && n >= d[1] + 2) break;  // ja leu a mensagem toda
  }
  if (n < 4 || d[0] != 0x03) return "";
  int l = d[1];
  const uint8_t *r = d + 2;
  if (l < 3 || l + 2 > n) return "";
  uint8_t h = r[0];
  if (!(h & 0x10)) return "";  // so registro curto
  int p = 1;
  uint8_t typeLen = r[p++];
  uint8_t payLen = r[p++];
  if (h & 0x08) p++;
  String type;
  for (int k = 0; k < typeLen; k++) type += (char)r[p + k];
  p += typeLen;
  if (type != "application/json") return "";
  String out;
  for (int k = 0; k < payLen && p + k < l; k++) out += (char)r[p + k];
  return out;
}

bool writeOpenSpool(const String &json, String &err) {
  uint8_t cc[16];
  if (!nfc.ntag2xx_ReadPage(3, cc) || cc[0] != 0xE1) { err = "Tag nao e NTAG"; return false; }
  const char *mime = "application/json";
  int mimeLen = strlen(mime), jsonLen = json.length();
  uint8_t rec[260];
  int n = 0;
  rec[n++] = 0x03;
  rec[n++] = 3 + mimeLen + jsonLen;
  rec[n++] = 0xD2;
  rec[n++] = mimeLen;
  rec[n++] = jsonLen;
  memcpy(rec + n, mime, mimeLen); n += mimeLen;
  memcpy(rec + n, json.c_str(), jsonLen); n += jsonLen;
  rec[n++] = 0xFE;
  while (n % 4) rec[n++] = 0;
  if (n > cc[2] * 8) { err = "Nao cabe na tag"; return false; }
  for (int i = 0; i < n; i += 4)
    if (!nfc.ntag2xx_WritePage(4 + i / 4, rec + i)) { err = "Falha ao gravar"; return false; }
  return true;
}

String openSpoolJson(const Fil &f, int spoolId, bool withBrand) {
  JsonDocument d;
  d["protocol"] = "openspool";
  d["version"] = "1.0";
  d["type"] = f.material.length() ? f.material : String("PLA");
  String c = f.color;
  if (c.length() && !c.startsWith("#")) c = "#" + c;
  d["color_hex"] = c.length() ? c : String("#FFFFFF");
  if (withBrand && f.vendor.length()) d["brand"] = f.vendor.substring(0, 16);
  d["spool_id"] = spoolId;
  String s;
  serializeJson(d, s);
  return s;
}

// ======================================================================
// telas
// ======================================================================
const Button bTara = {4, 200, 100, 36, "Tara"};
const Button bSettings = {216, 200, 100, 36, "Ajustes"};

const Button bBack = {4, 200, 100, 36, "Voltar"};
const Button bSaveW = {110, 200, 100, 36, "Salvar peso"};
const Button bPlace = {216, 200, 100, 36, "Colocar em"};

const Button bPrev = {4, 200, 70, 36, "<"};
const Button bNext = {246, 200, 70, 36, ">"};
const Button bCancelMid = {110, 200, 100, 36, "Cancelar"};

const Button bCancel = {4, 200, 116, 36, "Cancelar"};
const Button bOk = {200, 200, 116, 36, "Criar rolo"};

const Button bCal = {10, 50, 300, 38, "Calibrar balanca"};
const Button bColors = {10, 96, 300, 38, "Inverter cores da tela"};
const Button bWifi = {10, 142, 300, 38, "Wi-Fi e endereco do Spoolman"};

const Button bCalNext = {200, 200, 116, 36, "Proximo"};
const Button bM100 = {4, 140, 72, 40, "-100"};
const Button bM10 = {82, 140, 72, 40, "-10"};
const Button bP10 = {166, 140, 72, 40, "+10"};
const Button bP100 = {244, 140, 72, 40, "+100"};
const Button bCalSave = {200, 200, 116, 36, "Salvar"};

const Button bMsgOk = {110, 200, 100, 36, "OK"};

void drawWeightBig(int x, int y, float tare) {
  tft.setTextDatum(TR_DATUM);
  tft.setTextPadding(200);
  if (!scaleAlive()) {
    tft.setTextColor(C_BAD, C_BG);
    tft.drawString("balanca sem sinal", x, y + 14, 2);
  } else if (factor == 0) {
    tft.setTextColor(C_ACCENT, C_BG);
    tft.drawString("calibre a balanca", x, y + 14, 2);
  } else {
    tft.setTextColor(C_TEXT, C_BG);
    long g = lroundf(tare > 0 ? filamentGrams(tare) : grams());
    tft.drawString(String(g), x, y, 7);
  }
  tft.setTextPadding(0);
}

void drawHome() {
  tft.fillScreen(C_BG);
  drawHeader("Central NFC");
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("Peso na balanca (g)", 12, 40, 2);
  drawWeightBig(300, 64, 0);
  tft.setTextColor(C_ACCENT, C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Coloque o rolo e encoste a tag", 160, 150, 2);
  tft.setTextColor(C_MUTED, C_BG);
  if (WiFi.status() != WL_CONNECTED) tft.drawString("Sem Wi-Fi: toque Ajustes > Wi-Fi", 160, 174, 2);
  else if (!smOk) tft.drawString("Spoolman nao responde: " + fit(spoolmanUrl, 26), 160, 174, 1);
  drawButton(bTara);
  drawButton(bSettings);
}

void drawSpool() {
  tft.fillScreen(C_BG);
  drawHeader("Rolo");
  tft.fillRoundRect(10, 38, 40, 40, 6, hexTo565(spool.color));
  tft.drawRoundRect(10, 38, 40, 40, 6, C_LINE);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(fit(spool.vendor + " " + spool.material, 24), 60, 38, 2);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString(fit(spool.name, 30), 60, 58, 2);
  tft.drawString("#" + String(spool.id), 280, 38, 2);

  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("Agora na balanca (sem carretel)", 10, 90, 1);
  tft.drawString("No Spoolman", 10, 160, 1);
  tft.setTextColor(C_TEXT, C_BG);
  String saved = isnan(spool.remaining) ? String("-") : String(lroundf(spool.remaining)) + " g";
  tft.drawString(saved, 10, 172, 2);
  tft.setTextColor(C_MUTED, C_BG);
  tft.setTextDatum(TR_DATUM);
  tft.drawString("Local", 310, 160, 1);
  tft.setTextColor(C_ACCENT, C_BG);
  tft.drawString(spool.location.length() ? fit(spool.location, 16) : String("-"), 310, 172, 2);
  drawWeightBig(300, 104, spool.tare);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("g", 304, 134, 2);
  drawButton(bBack);
  drawButton(bSaveW, false, scaleReady() ? 0 : C_LINE);
  drawButton(bPlace, true);
}

void drawPlace() {
  tft.fillScreen(C_BG);
  drawHeader("Colocar em...");
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("Snapmaker U1", 6, 36, 2);
  tft.drawString("Bambu H2S - AMS 2 Pro", 6, 92 + 8, 2);
  for (int i = 0; i < 8; i++) {
    int row = i / 4, col = i % 4;
    Button b = {4 + col * 79, 54 + row * 64, 75, 40, PLACES[i].label + (row == 0 ? 3 : 4)};
    bool here = spool.location == PLACES[i].location;
    drawButton(b, here);
  }
  drawButton({4, 166, 154, 30, "H2S externo"}, spool.location == PLACES[8].location);
  drawButton({162, 166, 154, 30, "Estoque"}, spool.location == PLACES[9].location);
  drawButton({110, 204, 100, 32, "Voltar"});
}

int placeHit(int x, int y) {
  for (int i = 0; i < 8; i++) {
    int row = i / 4, col = i % 4;
    Button b = {4 + col * 79, 54 + row * 64, 75, 40, ""};
    if (hit(b, x, y)) return i;
  }
  if (hit({4, 166, 154, 30, ""}, x, y)) return 8;
  if (hit({162, 166, 154, 30, ""}, x, y)) return 9;
  if (hit({110, 204, 100, 32, ""}, x, y)) return -2;
  return -1;
}

void drawPick() {
  tft.fillScreen(C_BG);
  drawHeader("Tag nova: qual filamento?");
  int per = 5, pages = max(1, (nFils + per - 1) / per);
  for (int k = 0; k < per; k++) {
    int i = pickPage * per + k;
    if (i >= nFils) break;
    int y = 34 + k * 33;
    tft.fillRoundRect(4, y, 312, 30, 6, C_PANEL);
    tft.fillRoundRect(8, y + 4, 22, 22, 4, hexTo565(fils[i].color));
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(C_TEXT, C_PANEL);
    tft.drawString(fit(fils[i].vendor + " " + fils[i].material + " " + fils[i].name, 38), 38, y + 15, 2);
  }
  if (nFils == 0) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_ACCENT, C_BG);
    tft.drawString("Nenhum filamento no Spoolman.", 160, 90, 2);
    tft.setTextColor(C_MUTED, C_BG);
    tft.drawString("Cadastre em Filamentos e", 160, 115, 2);
    tft.drawString("encoste a tag de novo.", 160, 135, 2);
  }
  if (pages > 1) { drawButton(bPrev); drawButton(bNext); }
  drawButton(bCancelMid);
}

void drawConfirm() {
  const Fil &f = fils[pickedFil];
  tft.fillScreen(C_BG);
  drawHeader("Novo rolo");
  tft.fillRoundRect(10, 38, 40, 40, 6, hexTo565(f.color));
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(fit(f.vendor + " " + f.material, 24), 60, 38, 2);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString(fit(f.name, 30), 60, 58, 2);
  tft.drawString("Filamento (peso - carretel " + String(lroundf(f.tare)) + " g):", 10, 90, 1);
  drawWeightBig(300, 104, f.tare);
  tft.setTextColor(C_MUTED, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.drawString("g", 304, 134, 2);
  if (f.tare == 0) {
    tft.setTextColor(C_ACCENT, C_BG);
    tft.drawString("Sem peso do carretel vazio no Spoolman!", 10, 172, 1);
  }
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("Deixe a tag encostada ao criar.", 10, 184, 1);
  drawButton(bCancel);
  drawButton(bOk, true);
}

void drawSettings() {
  tft.fillScreen(C_BG);
  drawHeader("Ajustes");
  drawButton(bCal);
  drawButton(bColors);
  drawButton(bWifi);
  drawButton(bBack);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString(fit(spoolmanUrl, 34), 314, 205, 1);
  tft.drawString(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("sem Wi-Fi"), 314, 220, 1);
}

void drawCal1() {
  tft.fillScreen(C_BG);
  drawHeader("Calibrar 1/2");
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString("Tire tudo de cima da balanca", 10, 60, 2);
  tft.drawString("e toque Proximo.", 10, 80, 2);
  drawButton(bCancel);
  drawButton(bCalNext, true);
}

void drawCal2() {
  clearBody();
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString("Coloque um peso conhecido", 10, 44, 2);
  tft.drawString("e ajuste o valor:", 10, 64, 2);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(C_ACCENT, C_BG);
  tft.setTextPadding(140);
  tft.drawString(String(calRefGrams) + " g", 312, 92, 4);
  tft.setTextPadding(0);
  drawButton(bM100); drawButton(bM10); drawButton(bP10); drawButton(bP100);
  drawButton(bCancel);
  drawButton(bCalSave, true);
}

void drawMsg() {
  tft.fillScreen(C_BG);
  drawHeader(msgTitle.c_str());
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  int y = 80;
  String t = msgText;
  while (t.length()) {
    int nl = t.indexOf('\n');
    String line = nl < 0 ? t : t.substring(0, nl);
    t = nl < 0 ? "" : t.substring(nl + 1);
    tft.drawString(line, 160, y, 2);
    y += 22;
  }
  drawButton(bMsgOk, true);
}

void busy(const char *text) {
  tft.fillRect(40, 96, 240, 48, C_PANEL);
  tft.drawRect(40, 96, 240, 48, C_ACCENT);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_TEXT, C_PANEL);
  tft.drawString(text, 160, 120, 2);
}

void enter(Mode m) {
  mode = m;
  lastShownGrams = LONG_MIN;
  switch (m) {
    case M_HOME: drawHome(); break;
    case M_SPOOL: drawSpool(); break;
    case M_PLACE: drawPlace(); break;
    case M_PICK: drawPick(); break;
    case M_CONFIRM: drawConfirm(); break;
    case M_SETTINGS: drawSettings(); break;
    case M_CAL1: drawCal1(); break;
    case M_CAL2: drawCal2(); break;
    case M_MSG: drawMsg(); break;
  }
}

void showMsg(const String &title, const String &text, Mode back) {
  msgTitle = title;
  msgText = text;
  msgBack = back;
  enter(M_MSG);
}

// ======================================================================
// Wi-Fi
// ======================================================================
void wifiPortal(bool force) {
  WiFiManager wm;
  wm.setDebugOutput(false);
  wm.setConfigPortalTimeout(force ? 300 : 180);
  wm.setConnectTimeout(20);
  WiFiManagerParameter pUrl("spoolman", "Endereco do Spoolman", spoolmanUrl.c_str(), 80);
  wm.addParameter(&pUrl);

  tft.fillScreen(C_BG);
  drawHeader("Wi-Fi");
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(force ? "Configurar Wi-Fi:" : "Conectando no Wi-Fi...", 10, 40, 2);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("Se nao conectar, no celular:", 10, 70, 2);
  tft.drawString("1. Wi-Fi > rede  " + String(AP_NAME), 10, 92, 2);
  tft.drawString("2. Abre uma pagina (ou 192.168.4.1)", 10, 114, 2);
  tft.drawString("3. Configure WiFi > escolha a rede,", 10, 136, 2);
  tft.drawString("   senha e confira o Spoolman", 10, 158, 2);

  bool ok = force ? wm.startConfigPortal(AP_NAME) : wm.autoConnect(AP_NAME);
  String url = pUrl.getValue();
  url.trim();
  while (url.endsWith("/")) url.remove(url.length() - 1);
  if (url.length() && url != spoolmanUrl) {
    if (!url.startsWith("http")) url = "http://" + url;
    spoolmanUrl = url;
    savePrefs();
  }
  if (ok) checkSpoolman();
}

// ======================================================================
// acoes
// ======================================================================
void onTag() {
  String json = readOpenSpool();
  int id = 0;
  if (json.length()) {
    JsonDocument d;
    if (!deserializeJson(d, json)) id = d["spool_id"] | 0;
  }
  if (!smOk) checkSpoolman();
  if (!smOk) { showMsg("Sem Spoolman", "Nao consegui falar com o Spoolman.\nConfira o Wi-Fi em Ajustes.", M_HOME); return; }
  busy("Buscando o rolo...");
  if (id && loadSpool(id)) { enter(M_SPOOL); return; }
  int found = findSpoolByUid(curUidHex);
  if (found > 0 && loadSpool(found)) { enter(M_SPOOL); return; }
  if (found < 0) { showMsg("Erro", "Falha ao consultar o Spoolman.", M_HOME); return; }
  // tag nova
  busy("Carregando filamentos...");
  if (!loadFilaments()) { showMsg("Erro", "Falha ao ler os filamentos.", M_HOME); return; }
  pickPage = 0;
  enter(M_PICK);
}

void doCreate() {
  const Fil &f = fils[pickedFil];
  if (!scaleReady()) { showMsg("Balanca", "Calibre a balanca antes\n(Ajustes > Calibrar).", M_HOME); return; }
  if (!tagPresent) { showMsg("Tag", "Encoste a tag e toque\nCriar rolo de novo.", M_CONFIRM); return; }
  busy("Criando no Spoolman...");
  int id = createSpool(f, filamentGrams(f.tare));
  if (!id) { showMsg("Erro", "O Spoolman recusou o rolo.", M_HOME); return; }
  busy("Gravando a tag...");
  String err;
  bool ok = writeOpenSpool(openSpoolJson(f, id, true), err);
  if (!ok && err == "Nao cabe na tag") ok = writeOpenSpool(openSpoolJson(f, id, false), err);
  if (!ok) {
    showMsg("Tag nao gravada", "Rolo #" + String(id) + " criado, mas a tag\nnao foi gravada (" + err + ").\nEle sera achado pelo UID.", M_SPOOL);
    return;
  }
  enter(M_SPOOL);
}

void doSaveWeight() {
  if (!scaleReady()) return;
  float g = filamentGrams(spool.tare);
  busy("Salvando peso...");
  if (!patchSpool(spool.id, "{\"remaining_weight\":" + String(lroundf(g)) + "}"))
    showMsg("Erro", "Nao consegui salvar o peso.", M_SPOOL);
  else enter(M_SPOOL);
}

void doPlace(int i) {
  busy("Salvando local...");
  vacate(PLACES[i].location);
  String body = String("{\"location\":\"") + PLACES[i].location + "\"";
  if (scaleReady() && grams() > spool.tare + 5) body += ",\"remaining_weight\":" + String(lroundf(filamentGrams(spool.tare)));
  body += "}";
  if (!patchSpool(spool.id, body)) { showMsg("Erro", "Nao consegui salvar o local.", M_SPOOL); return; }
  enter(M_SPOOL);
}

// ======================================================================
// toque
// ======================================================================
void handleTouch() {
  if (!ts.touched() || millis() - lastTouch < 300) return;
  TS_Point p = ts.getPoint();
  lastTouch = millis();
  int x = constrain(map(p.x, 200, 3700, 0, 320), 0, 319);
  int y = constrain(map(p.y, 240, 3800, 0, 240), 0, 239);

  switch (mode) {
    case M_HOME:
      if (hit(bTara, x, y)) { offsetRaw = rawAvg; savePrefs(); lastShownGrams = LONG_MIN; }
      else if (hit(bSettings, x, y)) enter(M_SETTINGS);
      break;
    case M_SPOOL:
      if (hit(bBack, x, y)) enter(M_HOME);
      else if (hit(bSaveW, x, y)) doSaveWeight();
      else if (hit(bPlace, x, y)) enter(M_PLACE);
      break;
    case M_PLACE: {
      int i = placeHit(x, y);
      if (i == -2) enter(M_SPOOL);
      else if (i >= 0) doPlace(i);
      break;
    }
    case M_PICK: {
      int pages = max(1, (nFils + 4) / 5);
      if (hit(bCancelMid, x, y)) enter(M_HOME);
      else if (pages > 1 && hit(bPrev, x, y)) { pickPage = (pickPage + pages - 1) % pages; drawPick(); }
      else if (pages > 1 && hit(bNext, x, y)) { pickPage = (pickPage + 1) % pages; drawPick(); }
      else if (y >= 34 && y < 34 + 5 * 33) {
        int i = pickPage * 5 + (y - 34) / 33;
        if (i < nFils) { pickedFil = i; enter(M_CONFIRM); }
      }
      break;
    }
    case M_CONFIRM:
      if (hit(bCancel, x, y)) enter(M_HOME);
      else if (hit(bOk, x, y)) doCreate();
      break;
    case M_SETTINGS:
      if (hit(bBack, x, y)) enter(M_HOME);
      else if (hit(bCal, x, y)) enter(M_CAL1);
      else if (hit(bColors, x, y)) { invertColors = !invertColors; tft.invertDisplay(invertColors); savePrefs(); }
      else if (hit(bWifi, x, y)) { wifiPortal(true); enter(M_HOME); }
      break;
    case M_CAL1:
      if (hit(bCancel, x, y)) enter(M_SETTINGS);
      else if (hit(bCalNext, x, y)) { offsetRaw = rawAvg; enter(M_CAL2); }
      break;
    case M_CAL2: {
      int d = 0;
      if (hit(bM100, x, y)) d = -100;
      if (hit(bM10, x, y)) d = -10;
      if (hit(bP10, x, y)) d = 10;
      if (hit(bP100, x, y)) d = 100;
      if (d) { calRefGrams = constrain(calRefGrams + d, 10, 5000); drawCal2(); }
      else if (hit(bCancel, x, y)) { loadPrefs(); enter(M_SETTINGS); }
      else if (hit(bCalSave, x, y)) {
        long delta = rawAvg - offsetRaw;
        if (labs(delta) > 50) { factor = (float)delta / calRefGrams; savePrefs(); }
        enter(M_HOME);
      }
      break;
    }
    case M_MSG:
      if (hit(bMsgOk, x, y)) enter(msgBack);
      break;
  }
}

// ======================================================================
// NFC polling
// ======================================================================
void pollNfc() {
  if (!nfcOk) return;
  uint8_t uid[10], len = 0;
  bool found = nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &len, 50);
  if (!found) {
    if (tagPresent && millis() - lastTagSeen > 1500) tagPresent = false;
    return;
  }
  lastTagSeen = millis();
  bool same = len == curUidLen && memcmp(uid, curUid, len) == 0;
  tagPresent = true;
  if (same) return;  // mesma tag ainda encostada
  memcpy(curUid, uid, len);
  curUidLen = len;
  curUidHex = uidHex(uid, len);
  // so troca de rolo nas telas "neutras"
  if (mode == M_HOME || mode == M_SPOOL || mode == M_PICK) onTag();
}

// ======================================================================
// setup / loop
// ======================================================================
void setup() {
  loadPrefs();
  tft.init();
  tft.setRotation(1);
  tft.invertDisplay(invertColors);
  tft.fillScreen(C_BG);

  touchSPI.begin(TOUCH_CLK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
  ts.begin(touchSPI);
  ts.setRotation(1);

  Wire.begin(PIN_NFC_SDA, PIN_NFC_SCL);
  nfc.begin();
  nfcOk = nfc.getFirmwareVersion() != 0;
  if (nfcOk) nfc.SAMConfig();

  scale.begin(PIN_HX_DT, PIN_HX_SCK);

  WiFi.mode(WIFI_STA);
  wifiPortal(false);
  lastSmCheck = millis();
  enter(M_HOME);
}

void loop() {
  pollScale();
  pollNfc();
  handleTouch();

  // tag tirada: na tela inicial esquece a ultima, para poder ler a mesma de novo
  if (!tagPresent && curUidLen && mode == M_HOME) curUidLen = 0;

  if (millis() - lastSmCheck > 30000) {
    lastSmCheck = millis();
    bool before = smOk;
    if (WiFi.status() != WL_CONNECTED) { smOk = false; WiFi.reconnect(); }
    else checkSpoolman();
    if (before != smOk && mode == M_HOME) drawHome();
  }

  // atualiza so o numero do peso (sem redesenhar a tela toda)
  if (millis() - lastDraw > 300) {
    lastDraw = millis();
    long g = scaleReady() ? lroundf(grams()) : (scaleAlive() ? -999999 : -999998);
    if (g != lastShownGrams) {
      lastShownGrams = g;
      if (mode == M_HOME) drawWeightBig(300, 64, 0);
      if (mode == M_SPOOL) drawWeightBig(300, 104, spool.tare);
      if (mode == M_CONFIRM) drawWeightBig(300, 104, fils[pickedFil].tare);
    }
  }
}
