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
// Visual: Design System da Tridimenta (tema Grafite, coral como destaque, o degrade
// Molten so no simbolo "T"). Fonte Mont, gerada por tools/gerar_fontes.py em
// src/fontes_mont/ (fora do Git: a Mont e paga). Sem ela, usa as fontes da tela.
//
// GPIO1 (TX) e o SCK do HX711, por isso nao ha monitor serial neste firmware.

#include <Arduino.h>
#include <algorithm>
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

#if !defined(SEM_MONT) && __has_include("fontes_mont/mont.h")
#include "fontes_mont/mont.h"
#define TEM_MONT 1
#else
#define TEM_MONT 0
#endif

static const char *DEFAULT_SPOOLMAN = "http://192.168.31.87:7912";
static const char *AP_NAME = "Central-NFC";

// ---------- pinos fixos da CYD ----------
static const int TOUCH_CLK = 25, TOUCH_MISO = 39, TOUCH_MOSI = 32, TOUCH_CS = 33, TOUCH_IRQ = 36;

// ---------- cores (tokens do Design System da Tridimenta, tema Grafite) ----------
constexpr uint16_t rgb(uint32_t h) { return ((h >> 8) & 0xF800) | ((h >> 5) & 0x07E0) | ((h >> 3) & 0x001F); }
static const uint16_t C_BG = rgb(0x0D0E12);      // neutro 950: fundo
static const uint16_t C_SURF = rgb(0x14161B);    // 900 (ink): cartoes
static const uint16_t C_RAISED = rgb(0x23262F);  // 800: botoes, divisorias
static const uint16_t C_BORDER = rgb(0x383B43);  // 700
static const uint16_t C_DIM = rgb(0x4E525C);     // 600: desativado
static const uint16_t C_MUTED = rgb(0x8A8F9C);   // 400: texto secundario
static const uint16_t C_TEXT = rgb(0xF2F3F5);    // off-white
static const uint16_t C_CORAL = rgb(0xFF5C39);   // accent
static const uint16_t C_AMBER = rgb(0xFFB020);
static const uint16_t C_OK = rgb(0x22B573);
static const uint16_t C_WARN = rgb(0xEAB308);
static const uint16_t C_BAD = rgb(0xE5484D);

TFT_eSPI tft;
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(TOUCH_CS, TOUCH_IRQ);
Adafruit_PN532 nfc(255, 255, &Wire);
HX711 scale;
Preferences prefs;

// ---------- locais (impressora/slot) ----------
struct Place { const char *label; const char *location; };
const Place PLACES[] = {
  {"T1", "U1 T1"}, {"T2", "U1 T2"}, {"T3", "U1 T3"}, {"T4", "U1 T4"},
  {"A1", "H2S AMS A1"}, {"A2", "H2S AMS A2"}, {"A3", "H2S AMS A3"}, {"A4", "H2S AMS A4"},
  {"H2S externo", "H2S Externo"}, {"Estoque", "Estoque"},
};
const int N_PLACES = sizeof(PLACES) / sizeof(PLACES[0]);

// ---------- estado ----------
enum Mode { M_HOME, M_SPOOL, M_PLACE, M_PICK, M_CONFIRM, M_SETTINGS, M_CAL1, M_CAL2, M_MSG, M_TARE };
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

// tare = carretel efetivo (filamento, senao marca); ownTare/vendorTare = valor de cada um (NAN = vazio)
// line = 1a palavra do nome (linha do fabricante: Premium, Silk, Velvet...); shortName = o resto (a cor)
struct Fil { int id, vendorId; String vendor, name, material, color, line, shortName; float tare, ownTare, vendorTare; };
static const int MAX_FIL = 160;
Fil fils[MAX_FIL];
int nFils = 0, pickedFil = -1;

// escolha do filamento em etapas: marca -> linha -> cor (pula a etapa que so tem uma opcao)
bool pickForTare = false;  // aberta por "Pesar carretel vazio"
int pickLevel = 0, pickPage = 0;
String pickVendor, pickLine;
struct PickItem { int fil, count; };
PickItem pickItems[MAX_FIL];
int nPick = 0;

String msgTitle, msgText;
Mode msgBack = M_HOME;

// balanca: mediana de 5 leituras -> media movel de 10 medianas (HX711 a ~10 leituras/s)
static const int MED_N = 5, MA_N = 10;
long medBuf[MED_N], maBuf[MA_N];
int medCount = 0, medIdx = 0, maCount = 0, maIdx = 0;
long rawAvg = 0, offsetRaw = 0;
float factor = 0;
bool hxSeen = false;
uint32_t hxLastReady = 0, hxFirstSample = 0;
bool bootTared = false;
// zero automatico: leitura estavel = variacao < 1 g por 3 s
static const float ZT_RANGE_G = 8, ZT_STABLE_G = 1, ZT_RATE = 0.2f, DEADBAND_G = 2;
static const uint32_t ZT_STABLE_MS = 3000;
float stMin = 0, stMax = 0;
uint32_t stSince = 0;
int calRefGrams = 1000;
bool invertColors = false;

uint32_t lastTouch = 0, lastDraw = 0;
long lastShownGrams = LONG_MIN;

struct Button { int x, y, w, h; const char *label; };

void enter(Mode m);

// ======================================================================
// preferencias
// ======================================================================
void loadPrefs() {
  prefs.begin("central", true);
  factor = prefs.getFloat("factor", 0);
  offsetRaw = prefs.getLong("offset", 0);
  // nesta CYD (ILI9341) o tema escuro aparece sem inverter: padrao = false
  invertColors = prefs.getBool("invert", false);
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
bool scaleAlive() { return hxSeen && millis() - hxLastReady < 2000; }
bool scaleReady() { return scaleAlive() && factor != 0; }
float grams() { return factor == 0 ? NAN : (rawAvg - offsetRaw) / factor; }
float filamentGrams(float tare) { return max(0.0f, grams() - tare); }

// reinicia a deteccao de estabilidade (depois de tara, calibracao etc.)
void resetStable() { stSince = 0; }

// zero automatico: com o prato vazio e parado, puxa o zero devagar para compensar a deriva.
// Ajusta so na RAM; grava na flash apenas ao tocar em Tara.
void zeroTrack() {
  if (factor == 0 || mode == M_CAL1 || mode == M_CAL2) { resetStable(); return; }
  // estabilidade medida na leitura bruta filtrada (nao muda quando o zero e ajustado)
  float abs_g = rawAvg / factor;
  uint32_t now = millis();
  float lo = min(stMin, abs_g), hi = max(stMax, abs_g);
  if (stSince == 0 || hi - lo >= ZT_STABLE_G) {  // mexeu: recomeca a contar os 3 s
    stSince = now;
    stMin = stMax = abs_g;
    return;
  }
  stMin = lo;
  stMax = hi;
  if (now - stSince < ZT_STABLE_MS) return;
  if (fabsf(grams()) < ZT_RANGE_G) offsetRaw += lroundf((rawAvg - offsetRaw) * ZT_RATE);
}

void pollScale() {
  if (!scale.is_ready()) return;
  long v = scale.read();
  hxSeen = true;
  hxLastReady = millis();
  if (!hxFirstSample) hxFirstSample = hxLastReady;

  // mediana das ultimas 5 leituras (tira picos)
  medBuf[medIdx] = v;
  medIdx = (medIdx + 1) % MED_N;
  if (medCount < MED_N) medCount++;
  long s[MED_N];
  memcpy(s, medBuf, sizeof(long) * medCount);
  std::sort(s, s + medCount);
  long med = s[medCount / 2];

  // media movel de 10 sobre a mediana
  maBuf[maIdx] = med;
  maIdx = (maIdx + 1) % MA_N;
  if (maCount < MA_N) maCount++;
  long long sum = 0;
  for (int i = 0; i < maCount; i++) sum += maBuf[i];
  rawAvg = (long)(sum / maCount);

  // tara automatica no boot: ~2 s de leituras e filtro cheio; so se a balanca parece vazia
  if (!bootTared && maCount == MA_N && hxLastReady - hxFirstSample >= 2000) {
    bootTared = true;
    if (factor != 0 && fabsf(grams()) <= 20) offsetRaw = rawAvg;
    resetStable();
  }

  if (bootTared) zeroTrack();
}

// peso mostrado na tela: abaixo de 2 g mostra 0
long shownGrams(float tare) {
  float g = grams();
  if (fabsf(g) < DEADBAND_G) g = 0;
  return lroundf(tare > 0 ? max(0.0f, g - tare) : g);
}

// ======================================================================
// texto (Mont quando existir, senao as fontes da propria tela)
// ======================================================================
// Escala do Design System adaptada para 320x240:
//   F_OVER  12 SemiBold  overline (CAIXA ALTA) e metadados
//   F_BODY  15 Regular   corpo
//   F_LABEL 15 SemiBold  botoes e destaques
//   F_TITLE 19 Bold      titulos
//   F_VALUE 28 Bold      valores medios
//   F_BIG   58 Heavy     peso (so numeros)
enum FontId { F_OVER, F_BODY, F_LABEL, F_TITLE, F_VALUE, F_BIG };
enum Align { AL, AC, AR };

#if TEM_MONT
const uint8_t *const FONT_DATA[] = {MONT_OVERLINE, MONT_BODY, MONT_LABEL, MONT_TITLE, MONT_VALUE, MONT_BIG};
#endif
const uint8_t FONT_BUILTIN[] = {1, 2, 2, 2, 4, 7};
int curFont = -1;

void setFont(FontId f) {
  if (curFont == f) return;
#if TEM_MONT
  tft.loadFont(FONT_DATA[f]);
#else
  tft.setTextFont(FONT_BUILTIN[f]);
#endif
  curFont = f;
}

// Sem a Mont, as fontes da tela nao tem acento: troca por letra sem acento.
String tx(const String &s) {
#if TEM_MONT
  return s;
#else
  static const char *FOLD = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
  String o;
  for (int i = 0; i < (int)s.length(); i++) {
    uint8_t c = s[i];
    if (c == 0xC3 && i + 1 < (int)s.length() && (uint8_t)s[i + 1] >= 0x80) { o += FOLD[(uint8_t)s[++i] - 0x80]; continue; }
    if (c == 0xC2 && i + 1 < (int)s.length()) { i++; o += (uint8_t)s[i] == 0xB7 ? '-' : ' '; continue; }
    if (c == 0xE2 && i + 2 < (int)s.length()) { o += (uint8_t)s[i + 2] == 0xA6 ? "..." : "-"; i += 2; continue; }
    if (c >= 0x80) continue;
    o += (char)c;
  }
  return o;
#endif
}

int capH(FontId f) {
#if TEM_MONT
  return MONT_CAP[f];
#else
  static const uint8_t H[] = {8, 12, 12, 12, 18, 48};
  return H[f];
#endif
}

// y = topo das maiusculas
void text(const String &s, int x, int y, FontId f, uint16_t fg, uint16_t bg, Align a = AL) {
  setFont(f);
  tft.setTextColor(fg, bg);
#if TEM_MONT
  tft.setTextDatum(a == AL ? L_BASELINE : a == AC ? C_BASELINE : R_BASELINE);
  tft.drawString(s, x, y + MONT_CAP[f]);
#else
  tft.setTextDatum(a == AL ? TL_DATUM : a == AC ? TC_DATUM : TR_DATUM);
  tft.drawString(tx(s), x, y);
#endif
}

// centralizado na vertical em cy
void textMid(const String &s, int x, int cy, FontId f, uint16_t fg, uint16_t bg, Align a = AC) {
#if TEM_MONT
  text(s, x, cy - (MONT_CAP[f] + 1) / 2, f, fg, bg, a);
#else
  setFont(f);
  tft.setTextColor(fg, bg);
  tft.setTextDatum(a == AL ? ML_DATUM : a == AC ? MC_DATUM : MR_DATUM);
  tft.drawString(tx(s), x, cy);
#endif
}

int textW(const String &s, FontId f) {
  setFont(f);
  return tft.textWidth(tx(s));
}

// corta o texto (com "...") para caber em maxW pixels
String fitW(const String &s, FontId f, int maxW) {
  if (textW(s, f) <= maxW) return s;
  String t = s;
  while (t.length()) {
    int n = t.length() - 1;
    while (n > 0 && ((uint8_t)t[n] & 0xC0) == 0x80) n--;  // nao corta letra acentuada no meio
    t.remove(n);
    t.trim();
    if (textW(t + "…", f) <= maxW) return t + "…";
  }
  return t;
}

// ======================================================================
// desenho
// ======================================================================
uint16_t mix(uint32_t a, uint32_t b, float t) {
  uint8_t r = ((a >> 16) & 0xFF) + (((int)((b >> 16) & 0xFF) - (int)((a >> 16) & 0xFF)) * t);
  uint8_t g = ((a >> 8) & 0xFF) + (((int)((b >> 8) & 0xFF) - (int)((a >> 8) & 0xFF)) * t);
  uint8_t bl = (a & 0xFF) + (((int)(b & 0xFF) - (int)(a & 0xFF)) * t);
  return tft.color565(r, g, bl);
}

// degrade Molten (vertical): ambar -> coral -> magenta
uint32_t molten888(float t) {
  auto lerp = [](uint32_t a, uint32_t b, float k) -> uint32_t {
    uint32_t o = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
      int ca = (a >> sh) & 0xFF, cb = (b >> sh) & 0xFF;
      o |= (uint32_t)(ca + (cb - ca) * k) << sh;
    }
    return o;
  };
  return t < 0.5f ? lerp(0xFFB020, 0xFF5C39, t * 2) : lerp(0xFF5C39, 0xE8318C, (t - 0.5f) * 2);
}

// simbolo "T" da Tridimenta, em degrade Molten. layers = linhas de camada (impressao FDM).
void drawT(int x, int y, int h, bool layers) {
  float s = h / 470.0f;
  int w = lroundf(408 * s), barH = lroundf(129 * s);
  int sx = x + lroundf(127.5f * s), sw = lroundf(153 * s);
  for (int r = 0; r < h; r++) {
    uint32_t c = molten888(r / (float)(h - 1));
    uint16_t c565 = mix(c, c, 0);
    if (layers) {
      int m = r % 6;
      if (m == 0) c565 = mix(c, 0xFFFFFF, 0.16f);
      else if (m == 5) c565 = mix(c, 0x000000, 0.12f);
    }
    if (r < barH) tft.drawFastHLine(x, y + r, w, c565);
    else tft.drawFastHLine(sx, y + r, sw, c565);
  }
}

enum Style { S_SEC, S_PRI, S_OFF };

// botao em pilula (r < 0) ou bloco com cantos de r px
void drawButton(const Button &b, Style st = S_SEC, int r = -1) {
  if (r < 0) r = b.h / 2;
  uint16_t bg = st == S_PRI ? C_CORAL : st == S_OFF ? C_SURF : C_RAISED;
  uint16_t fg = st == S_OFF ? C_DIM : C_TEXT;
  tft.fillSmoothRoundRect(b.x, b.y, b.w, b.h, r, bg, C_BG);
  textMid(b.label, b.x + b.w / 2, b.y + b.h / 2, F_LABEL, fg, bg);
}

bool hit(const Button &b, int x, int y) { return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h; }

uint16_t hexTo565(const String &hex) {
  String h = hex;
  if (h.startsWith("#")) h = h.substring(1);
  if (h.length() < 6) return C_MUTED;
  long v = strtol(h.substring(0, 6).c_str(), nullptr, 16);
  return tft.color565((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

// amostra da cor do filamento (com borda, para cores escuras aparecerem no fundo grafite)
void swatch(int x, int y, int size, const String &hex, uint16_t bg = C_BG) {
  tft.fillSmoothRoundRect(x, y, size, size, size / 4, C_BORDER, bg);
  tft.fillSmoothRoundRect(x + 1, y + 1, size - 2, size - 2, size / 4 - 1, hexTo565(hex), C_BORDER);
}

// Cabecalho: simbolo T + titulo. Com status = bolinhas NFC / Wi-Fi / Spoolman a direita.
void drawHeader(const String &title, bool status = false) {
  tft.fillRect(0, 0, 320, 34, C_BG);
  drawT(12, 8, 18, false);
  int right = 310;
  if (status) {
    struct { const char *l; bool ok; } st[] = {
      {"Spoolman", smOk}, {"Wi-Fi", WiFi.status() == WL_CONNECTED}, {"NFC", nfcOk}};
    for (auto &s : st) {
      tft.fillSmoothCircle(right - 3, 17, 3, s.ok ? C_OK : C_BAD, C_BG);
      right -= 10;
      textMid(s.l, right, 17, F_OVER, C_MUTED, C_BG, AR);
      right -= textW(s.l, F_OVER) + 10;
    }
  }
  textMid(fitW(title, F_TITLE, right - 36 - 4), 36, 17, F_TITLE, C_TEXT, C_BG, AL);
  tft.drawFastHLine(0, 34, 320, C_RAISED);
}

void clearBody() { tft.fillRect(0, 35, 320, 205, C_BG); }

// Peso grande. Desenhado num sprite (fora da tela) e copiado de uma vez: nao pisca.
static const int BIG_H = 52;

void bigValue(int x, int y, int w, Align a, const String &s, bool isNum, uint16_t col) {
  TFT_eSprite spr(&tft);
  if (!spr.createSprite(w, BIG_H)) {  // sem memoria: desenha direto
    tft.fillRect(x, y, w, BIG_H, C_BG);
    textMid(s + (isNum ? " g" : ""), a == AL ? x : a == AC ? x + w / 2 : x + w, y + BIG_H / 2, isNum ? F_VALUE : F_LABEL, col, C_BG, a);
    return;
  }
  spr.fillSprite(C_BG);
#if TEM_MONT
  if (isNum) {
    const int gap = 6;
    spr.loadFont(MONT_TITLE);
    int wu = spr.textWidth("g");
    spr.loadFont(MONT_BIG);
    int wn = spr.textWidth(s);
    int total = wn + gap + wu;
    int x0 = a == AL ? 0 : a == AC ? (w - total) / 2 : w - total;
    int base = 4 + MONT_CAP[F_BIG];
    spr.setTextDatum(L_BASELINE);
    spr.setTextColor(col, C_BG);
    spr.drawString(s, x0, base);
    spr.loadFont(MONT_TITLE);
    spr.setTextColor(C_MUTED, C_BG);
    spr.drawString("g", x0 + wn + gap, base);
  } else {
    spr.loadFont(MONT_LABEL);
    spr.setTextDatum(a == AL ? L_BASELINE : a == AC ? C_BASELINE : R_BASELINE);
    spr.setTextColor(col, C_BG);
    spr.drawString(s, a == AL ? 0 : a == AC ? w / 2 : w, BIG_H / 2 + MONT_CAP[F_LABEL] / 2);
  }
  spr.unloadFont();
#else
  if (isNum) {
    spr.setTextFont(7);
    int wn = spr.textWidth(s);
    spr.setTextFont(4);
    int wu = spr.textWidth("g");
    int total = wn + 6 + wu;
    int x0 = a == AL ? 0 : a == AC ? (w - total) / 2 : w - total;
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(col, C_BG);
    spr.drawString(s, x0, 2, 7);
    spr.setTextColor(C_MUTED, C_BG);
    spr.drawString("g", x0 + wn + 6, 22, 4);
  } else {
    spr.setTextDatum(a == AL ? ML_DATUM : a == AC ? MC_DATUM : MR_DATUM);
    spr.setTextColor(col, C_BG);
    spr.drawString(tx(s), a == AL ? 0 : a == AC ? w / 2 : w, BIG_H / 2, 2);
  }
#endif
  spr.pushSprite(x, y);
  spr.deleteSprite();
}

void drawWeight(int x, int y, int w, Align a, float tare) {
  if (!scaleAlive()) bigValue(x, y, w, a, "balança sem sinal", false, C_BAD);
  else if (factor == 0) bigValue(x, y, w, a, "calibre a balança", false, C_AMBER);
  else bigValue(x, y, w, a, String(shownGrams(tare)), true, C_TEXT);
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

// peso do carretel vazio: o do rolo, senao o do filamento, senao o da marca (0 conta como vazio)
float tareOf(JsonVariantConst sp) {
  float a = sp["spool_weight"] | 0.0f;
  if (a > 0) return a;
  float b = sp["filament"]["spool_weight"] | 0.0f;
  if (b > 0) return b;
  return sp["filament"]["vendor"]["empty_spool_weight"] | 0.0f;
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
  filter[0]["vendor"]["id"] = true;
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
    x.vendorId = f["vendor"]["id"] | 0;
    int sp = x.name.indexOf(' ');
    x.line = sp > 0 ? x.name.substring(0, sp) : String("");
    x.shortName = sp > 0 ? x.name.substring(sp + 1) : x.name;
    float own = f["spool_weight"] | 0.0f, ven = f["vendor"]["empty_spool_weight"] | 0.0f;
    x.ownTare = own > 0 ? own : NAN;
    x.vendorTare = ven > 0 ? ven : NAN;
    x.tare = own > 0 ? own : (ven > 0 ? ven : 0);
  }
  return true;
}

// Grava o peso do carretel vazio no Spoolman: no filamento ou na marca (vale para os
// filamentos dela sem peso proprio). Atualiza tambem os rolos que tinham o valor antigo
// (ou nenhum). Retorna quantos rolos mudaram, ou -1 se falhou.
int saveEmptySpool(Fil &f, float g, bool wholeVendor) {
  String w = String(lroundf(g));
  float old;
  String q;
  if (wholeVendor) {
    if (!f.vendorId) return -1;
    if (httpCall("PATCH", "/api/v1/vendor/" + String(f.vendorId), "{\"empty_spool_weight\":" + w + "}", nullptr) != 200) return -1;
    old = f.vendorTare;
    q = "filament.vendor.id=" + String(f.vendorId);
  } else {
    if (httpCall("PATCH", "/api/v1/filament/" + String(f.id), "{\"spool_weight\":" + w + "}", nullptr) != 200) return -1;
    old = f.tare;
    q = "filament.id=" + String(f.id);
  }
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["spool_weight"] = true;
  filter[0]["filament"]["spool_weight"] = true;
  JsonDocument d;
  if (httpCall("GET", "/api/v1/spool?" + q, "", &d, &filter) != 200) return 0;
  int n = 0;
  for (JsonVariantConst sp : d.as<JsonArrayConst>()) {
    float cur = sp["spool_weight"] | 0.0f;
    // na marca: nao mexe em rolos de filamentos que tem peso proprio
    if (wholeVendor && (sp["filament"]["spool_weight"] | 0.0f) > 0) continue;
    if (cur > 0 && !(old > 0 && fabsf(cur - old) < 0.5f)) continue;  // rolo com peso proprio diferente
    if (httpCall("PATCH", "/api/v1/spool/" + String(sp["id"] | 0), "{\"spool_weight\":" + w + "}", nullptr) == 200) n++;
  }
  // atualiza a lista local
  for (int i = 0; i < nFils; i++) {
    Fil &x = fils[i];
    if (wholeVendor && x.vendorId == f.vendorId) { x.vendorTare = g; if (!(x.ownTare > 0)) x.tare = g; }
    if (!wholeVendor && x.id == f.id) { x.ownTare = g; x.tare = g; }
  }
  return n;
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
// telas (320 x 240; margem 10-12 px; barra de botoes embaixo em y = 192)
// ======================================================================
const Button bTara = {10, 192, 145, 40, "Tara"};
const Button bSettings = {165, 192, 145, 40, "Ajustes"};

const Button bBack = {10, 192, 64, 40, "Voltar"};
const Button bSaveW = {82, 192, 112, 40, "Salvar peso"};
const Button bPlace = {202, 192, 108, 40, "Colocar em"};

const Button bPrev = {10, 192, 64, 40, "<"};
const Button bNext = {246, 192, 64, 40, ">"};
const Button bCancelMid = {100, 192, 120, 40, "Cancelar"};

const Button bCancel = {10, 192, 145, 40, "Cancelar"};
const Button bOk = {165, 192, 145, 40, "Criar rolo"};

const Button bCal = {10, 42, 300, 33, "Calibrar balança"};
const Button bEmpty = {10, 79, 300, 33, "Pesar carretel vazio"};
const Button bColors = {10, 116, 300, 33, "Inverter cores da tela"};
const Button bWifi = {10, 153, 300, 33, "Wi-Fi e Spoolman"};

const Button bTareVendor = {82, 192, 112, 40, "Marca toda"};
const Button bTareSave = {202, 192, 108, 40, "Salvar"};
const Button bSetBack = {10, 192, 100, 40, "Voltar"};

const Button bCalNext = {165, 192, 145, 40, "Próximo"};
const Button bM100 = {10, 144, 70, 38, "-100"};
const Button bM10 = {86, 144, 70, 38, "-10"};
const Button bP10 = {162, 144, 70, 38, "+10"};
const Button bP100 = {238, 144, 70, 38, "+100"};
const Button bCalSave = {165, 192, 145, 40, "Salvar"};

const Button bMsgOk = {100, 192, 120, 40, "OK"};

// "sem contato" (tag NFC): ponto + 3 arcos, em coral
void nfcIcon(int cx, int cy, uint16_t bg) {
  tft.fillSmoothCircle(cx - 8, cy, 3, C_CORAL, bg);
  for (int r = 8; r <= 18; r += 5) tft.drawSmoothArc(cx - 8, cy, r, r - 1, 220, 320, C_CORAL, bg, true);
}

void drawHome() {
  tft.fillScreen(C_BG);
  drawHeader("Central NFC");
  text("PESO NA BALANÇA", 160, 48, F_OVER, C_MUTED, C_BG, AC);
  drawWeight(10, 62, 300, AC, 0);

  tft.fillSmoothRoundRect(10, 124, 300, 58, 12, C_SURF, C_BG);
  nfcIcon(30, 153, C_SURF);
  text(fitW("Coloque o rolo e encoste a tag", F_LABEL, 246), 54, 138, F_LABEL, C_TEXT, C_SURF);
  // linha de status (substitui as bolinhas do cabecalho nesta tela)
  String host = spoolmanUrl;
  host.replace("http://", "");
  host.replace("https://", "");
  String st;
  uint16_t sc;
  if (!nfcOk) { st = "Leitor NFC não responde"; sc = C_BAD; }
  else if (WiFi.status() != WL_CONNECTED) { st = "Sem Wi-Fi: toque em Ajustes > Wi-Fi"; sc = C_WARN; }
  else if (!smOk) { st = "Spoolman não responde: " + host; sc = C_BAD; }
  else { st = "Spoolman · " + host; sc = C_OK; }
  tft.fillSmoothCircle(57, 164, 3, sc, C_SURF);
  text(fitW(st, F_OVER, 236), 66, 160, F_OVER, sc == C_OK ? C_MUTED : sc, C_SURF);

  drawButton(bTara);
  drawButton(bSettings);
}

// topo das telas de rolo: cor + fabricante/material + nome
void drawSpoolTop(const String &color, const String &line1, const String &line2) {
  swatch(12, 44, 36, color);
  text(fitW(line1, F_TITLE, 250), 58, 46, F_TITLE, C_TEXT, C_BG);
  text(fitW(line2, F_BODY, 250), 58, 68, F_BODY, C_MUTED, C_BG);
}

void drawSpool() {
  tft.fillScreen(C_BG);
  drawHeader("Rolo #" + String(spool.id));
  drawSpoolTop(spool.color, spool.vendor + " " + spool.material, spool.name);
  text("NA BALANÇA · SEM CARRETEL", 12, 94, F_OVER, C_MUTED, C_BG);
  drawWeight(12, 104, 296, AL, spool.tare);

  String saved = isnan(spool.remaining) ? String("-") : String(lroundf(spool.remaining)) + " g";
  text("No Spoolman", 12, 168, F_BODY, C_MUTED, C_BG);
  text(saved, 12 + textW("No Spoolman", F_BODY) + 6, 168, F_LABEL, C_TEXT, C_BG);
  String loc = spool.location.length() ? spool.location : String("-");
  int wl = textW(loc, F_LABEL);
  text(loc, 308, 168, F_LABEL, C_CORAL, C_BG, AR);
  text("Local", 308 - wl - 6, 168, F_BODY, C_MUTED, C_BG, AR);

  drawButton(bBack);
  drawButton(bSaveW, scaleReady() ? S_SEC : S_OFF);
  drawButton(bPlace, S_PRI);
}

Button placeBtn(int i) {
  if (i < 8) return {10 + (i % 4) * 76, i < 4 ? 54 : 112, 70, 38, PLACES[i].label};
  if (i == 8) return {10, 156, 145, 30, PLACES[8].label};
  return {165, 156, 145, 30, PLACES[9].label};
}
const Button bPlaceBack = {100, 194, 120, 38, "Voltar"};

void drawPlace() {
  tft.fillScreen(C_BG);
  drawHeader("Colocar em");
  text("SNAPMAKER U1", 12, 42, F_OVER, C_MUTED, C_BG);
  text("BAMBU H2S · AMS 2 PRO", 12, 100, F_OVER, C_MUTED, C_BG);
  for (int i = 0; i < N_PLACES; i++)
    drawButton(placeBtn(i), spool.location == PLACES[i].location ? S_PRI : S_SEC, 10);
  drawButton(bPlaceBack);
}

int placeHit(int x, int y) {
  for (int i = 0; i < N_PLACES; i++)
    if (hit(placeBtn(i), x, y)) return i;
  if (hit(bPlaceBack, x, y)) return -2;
  return -1;
}

String lineKey(const Fil &f) {
  String k = f.material + " " + f.line;
  k.trim();
  return k;
}

String pickKey(const PickItem &it) {
  const Fil &f = fils[it.fil];
  return pickLevel == 0 ? f.vendor : pickLevel == 1 ? lineKey(f) : f.shortName;
}

// monta a lista da etapa atual; autoAdvance = pula etapas com uma opcao so
void buildPick(bool autoAdvance) {
  while (true) {
    nPick = 0;
    for (int i = 0; i < nFils; i++) {
      const Fil &f = fils[i];
      if (pickLevel >= 1 && f.vendor != pickVendor) continue;
      if (pickLevel >= 2 && lineKey(f) != pickLine) continue;
      if (pickLevel < 2) {
        String key = pickLevel == 0 ? f.vendor : lineKey(f);
        int j = 0;
        while (j < nPick && pickKey(pickItems[j]) != key) j++;
        if (j < nPick) { pickItems[j].count++; continue; }
      }
      pickItems[nPick++] = {i, 1};
    }
    std::sort(pickItems, pickItems + nPick, [](const PickItem &a, const PickItem &b) { return pickKey(a) < pickKey(b); });
    pickPage = 0;
    if (!autoAdvance || pickLevel >= 2 || nPick != 1) return;
    if (pickLevel == 0) pickVendor = fils[pickItems[0].fil].vendor;
    else pickLine = lineKey(fils[pickItems[0].fil]);
    pickLevel++;
  }
}

void startPick(bool forTare) {
  pickForTare = forTare;
  pickLevel = 0;
  buildPick(true);
}

int pickPer() { return pickLevel < 2 ? 5 : 8; }
int pickPages() { return max(1, (nPick + pickPer() - 1) / pickPer()); }

// marca/linha: lista de 5 por pagina; cor: grade 2 x 4 (nome em ate 2 linhas)
Button pickRect(int k) {
  if (pickLevel < 2) return {10, 42 + k * 30, 300, 27, ""};
  return {10 + (k % 2) * 152, 42 + (k / 2) * 37, 148, 34, ""};
}

// quebra o nome em 2 linhas de ate maxW px (a 2a e cortada com "..." se precisar)
void wrap2(const String &s, FontId f, int maxW, String &l1, String &l2) {
  l1 = s;
  l2 = "";
  if (textW(s, f) <= maxW) return;
  int cut = -1;
  for (int i = 0; i < (int)s.length(); i++)
    if (s[i] == ' ' && textW(s.substring(0, i), f) <= maxW) cut = i;
  if (cut < 0) { l1 = fitW(s, f, maxW); return; }
  l1 = s.substring(0, cut);
  l2 = s.substring(cut + 1);
  if (l2.startsWith("– ")) l2 = l2.substring(4);  // nao comeca a linha com travessao
  l2 = fitW(l2, f, maxW);
}

const Button bPickBack = {100, 192, 120, 40, "Voltar"};

void drawPick() {
  tft.fillScreen(C_BG);
  int pages = pickPages(), per = pickPer();
  String title = pickLevel == 0 ? String(pickForTare ? "Carretel: qual marca?" : "Qual marca?")
               : pickLevel == 1 ? pickVendor : pickVendor + " " + pickLine;
  if (pages > 1) title += " " + String(pickPage + 1) + "/" + String(pages);
  drawHeader(title);
  for (int k = 0; k < per; k++) {
    int i = pickPage * per + k;
    if (i >= nPick) break;
    const PickItem &it = pickItems[i];
    const Fil &f = fils[it.fil];
    Button r = pickRect(k);
    tft.fillSmoothRoundRect(r.x, r.y, r.w, r.h, 8, C_SURF, C_BG);
    if (pickLevel < 2) {
      textMid(fitW(pickKey(it), F_LABEL, 240), r.x + 14, r.y + r.h / 2, F_LABEL, C_TEXT, C_SURF, AL);
      textMid(String(it.count), r.x + r.w - 14, r.y + r.h / 2, F_OVER, C_MUTED, C_SURF, AR);
    } else {
      swatch(r.x + 6, r.y + (r.h - 15) / 2, 15, f.color, C_SURF);
      String l1, l2;
      wrap2(f.shortName, F_OVER, r.w - 32, l1, l2);
      if (!l2.length()) textMid(l1, r.x + 27, r.y + r.h / 2, F_OVER, C_TEXT, C_SURF, AL);
      else {
        textMid(l1, r.x + 27, r.y + r.h / 2 - 7, F_OVER, C_TEXT, C_SURF, AL);
        textMid(l2, r.x + 27, r.y + r.h / 2 + 7, F_OVER, C_TEXT, C_SURF, AL);
      }
    }
  }
  if (nFils == 0) {
    text("Nenhum filamento no Spoolman", 160, 80, F_LABEL, C_AMBER, C_BG, AC);
    text("Cadastre em Filamentos e", 160, 108, F_BODY, C_MUTED, C_BG, AC);
    text("encoste a tag de novo.", 160, 128, F_BODY, C_MUTED, C_BG, AC);
  }
  if (pages > 1) { drawButton(bPrev); drawButton(bNext); }
  drawButton(pickLevel == 0 ? bCancelMid : bPickBack);
}

void pickChoose(int i) {
  const Fil &f = fils[pickItems[i].fil];
  if (pickLevel == 0) { pickVendor = f.vendor; pickLevel = 1; buildPick(true); drawPick(); }
  else if (pickLevel == 1) { pickLine = lineKey(f); pickLevel = 2; buildPick(true); drawPick(); }
  else { pickedFil = pickItems[i].fil; enter(pickForTare ? M_TARE : M_CONFIRM); }
}

// volta uma etapa (pulando as que tinham uma opcao so); da primeira, sai
void pickBack() {
  while (pickLevel > 0) {
    pickLevel--;
    buildPick(false);
    if (nPick > 1) { drawPick(); return; }
  }
  enter(pickForTare ? M_SETTINGS : M_HOME);
}

void drawConfirm() {
  const Fil &f = fils[pickedFil];
  tft.fillScreen(C_BG);
  drawHeader("Novo rolo");
  drawSpoolTop(f.color, f.vendor + " " + f.material, f.name);
  text("NA BALANÇA · SEM O CARRETEL (" + String(lroundf(f.tare)) + " G)", 12, 94, F_OVER, C_MUTED, C_BG);
  drawWeight(12, 104, 296, AL, f.tare);
  if (f.tare == 0) text("Sem peso do carretel: Ajustes > Pesar", 12, 168, F_LABEL, C_WARN, C_BG);
  else text("Deixe a tag encostada ao criar.", 12, 168, F_BODY, C_MUTED, C_BG);
  drawButton(bCancel);
  drawButton(bOk, S_PRI);
}

// pesar carretel vazio e salvar no Spoolman (filamento ou marca)
void drawTare() {
  const Fil &f = fils[pickedFil];
  tft.fillScreen(C_BG);
  drawHeader("Carretel vazio");
  drawSpoolTop(f.color, f.vendor + " " + f.material, f.name);
  text("CARRETEL VAZIO NA BALANÇA", 12, 94, F_OVER, C_MUTED, C_BG);
  drawWeight(12, 104, 296, AL, 0);
  String now = f.ownTare > 0 ? String(lroundf(f.ownTare)) + " g"
             : f.vendorTare > 0 ? String(lroundf(f.vendorTare)) + " g (marca)" : String("nenhum");
  text("No Spoolman", 12, 168, F_BODY, C_MUTED, C_BG);
  text(now, 12 + textW("No Spoolman", F_BODY) + 6, 168, F_LABEL, C_TEXT, C_BG);
  drawButton(bBack);
  drawButton(bTareVendor, f.vendorId ? S_SEC : S_OFF);
  drawButton(bTareSave, S_PRI);
}

void drawSettingsRow(const Button &b) {
  tft.fillSmoothRoundRect(b.x, b.y, b.w, b.h, 10, C_SURF, C_BG);
  textMid(b.label, b.x + 14, b.y + b.h / 2, F_LABEL, C_TEXT, C_SURF, AL);
  textMid(">", b.x + b.w - 14, b.y + b.h / 2, F_LABEL, C_MUTED, C_SURF, AR);
}

void drawSettings() {
  tft.fillScreen(C_BG);
  drawHeader("Ajustes", true);
  drawSettingsRow(bCal);
  drawSettingsRow(bEmpty);
  drawSettingsRow(bColors);
  drawSettingsRow(bWifi);
  drawButton(bSetBack);
  text(fitW(spoolmanUrl, F_OVER, 190), 310, 198, F_OVER, C_MUTED, C_BG, AR);
  text(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("sem Wi-Fi"), 310, 216, F_OVER, C_MUTED, C_BG, AR);
}

void drawCal1() {
  tft.fillScreen(C_BG);
  drawHeader("Calibrar · 1 de 2");
  text("Tire tudo de cima da balança", 12, 60, F_LABEL, C_TEXT, C_BG);
  text("e toque em Próximo.", 12, 84, F_BODY, C_MUTED, C_BG);
  drawButton(bCancel);
  drawButton(bCalNext, S_PRI);
}

void drawCalValue() { bigValue(10, 84, 300, AC, String(calRefGrams), true, C_AMBER); }

void drawCal2() {
  tft.fillScreen(C_BG);
  drawHeader("Calibrar · 2 de 2");
  text("Coloque um peso conhecido", 12, 46, F_LABEL, C_TEXT, C_BG);
  text("e ajuste o valor:", 12, 68, F_BODY, C_MUTED, C_BG);
  drawCalValue();
  drawButton(bM100, S_SEC, 10); drawButton(bM10, S_SEC, 10); drawButton(bP10, S_SEC, 10); drawButton(bP100, S_SEC, 10);
  drawButton(bCancel);
  drawButton(bCalSave, S_PRI);
}

void drawMsg() {
  tft.fillScreen(C_BG);
  drawHeader(msgTitle);
  int y = 70;
  String t = msgText;
  while (t.length()) {
    int nl = t.indexOf('\n');
    String line = nl < 0 ? t : t.substring(0, nl);
    t = nl < 0 ? "" : t.substring(nl + 1);
    text(fitW(line, F_BODY, 296), 160, y, F_BODY, C_TEXT, C_BG, AC);
    y += 24;
  }
  drawButton(bMsgOk, S_PRI);
}

void busy(const char *msg) {
  tft.fillSmoothRoundRect(40, 92, 240, 56, 12, C_RAISED, C_BG);
  tft.fillSmoothCircle(64, 120, 4, C_CORAL, C_RAISED);
  textMid(fitW(msg, F_LABEL, 196), 172, 120, F_LABEL, C_TEXT, C_RAISED);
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
    case M_TARE: drawTare(); break;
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
void drawSplash(const char *status) {
  tft.fillScreen(C_BG);
  drawT(121, 34, 90, true);  // o "T" grande, com as linhas de camada
  text("Central NFC", 160, 144, F_TITLE, C_TEXT, C_BG, AC);
  text(status, 160, 172, F_BODY, C_MUTED, C_BG, AC);
  text("TRIDIMENTA", 160, 218, F_OVER, C_DIM, C_BG, AC);
}

void drawStep(int n, int y, const String &a, const String &b = "") {
  tft.fillSmoothCircle(24, y + 6, 11, C_RAISED, C_BG);
  textMid(String(n), 24, y + 6, F_LABEL, C_TEXT, C_RAISED);
  text(a, 44, y, F_BODY, C_TEXT, C_BG);
  if (b.length()) text(b, 44 + textW(a, F_BODY) + 5, y, F_LABEL, C_CORAL, C_BG);
}

// Cancelar (aberto por Ajustes) volta para o Wi-Fi de antes; Sem Wi-Fi (no boot) segue sem rede
const Button bPortalCancel = {100, 192, 120, 40, "Cancelar"};
const Button bPortalSkip = {100, 192, 120, 40, "Sem Wi-Fi"};
bool portalForce = false;

void drawPortal() {
  tft.fillScreen(C_BG);
  drawHeader("Configurar Wi-Fi");
  text("No celular:", 12, 46, F_BODY, C_MUTED, C_BG);
  drawStep(1, 74, "Entre na rede", AP_NAME);
  drawStep(2, 106, "Abre uma página (ou 192.168.4.1)");
  drawStep(3, 138, "Configure WiFi: rede e senha");
  text("Na mesma página: endereço do Spoolman.", 12, 168, F_OVER, C_MUTED, C_BG);
  drawButton(portalForce ? bPortalCancel : bPortalSkip);
}

// pagina do portal no celular com as cores da Tridimenta
static const char *PORTAL_CSS =
  "<style>body{background:#0D0E12;color:#F2F3F5;font-family:system-ui,sans-serif}"
  "button{background:#FF5C39;color:#F2F3F5;border:0;border-radius:999px;line-height:2.6rem;font-weight:600}"
  "input,select{background:#14161B;color:#F2F3F5;border:1px solid #383B43;border-radius:12px}"
  "a{color:#FF5C39}.msg{background:#14161B;border-color:#383B43;color:#F2F3F5}</style>";

bool getTouch(int &x, int &y) {
  if (!ts.touched() || millis() - lastTouch < 300) return false;
  TS_Point p = ts.getPoint();
  lastTouch = millis();
  x = constrain(map(p.x, 200, 3700, 0, 320), 0, 319);
  y = constrain(map(p.y, 240, 3800, 0, 240), 0, 239);
  return true;
}

void wifiPortal(bool force) {
  portalForce = force;
  WiFiManager wm;
  wm.setConfigPortalBlocking(false);  // o portal roda aqui embaixo, para dar para cancelar
  wm.setDebugOutput(false);
  wm.setConfigPortalTimeout(force ? 300 : 180);
  wm.setConnectTimeout(20);
  wm.setTitle("Central NFC");
  wm.setCustomHeadElement(PORTAL_CSS);
  wm.setAPCallback([](WiFiManager *) { drawPortal(); });
  WiFiManagerParameter pUrl("spoolman", "Endereço do Spoolman", spoolmanUrl.c_str(), 80);
  wm.addParameter(&pUrl);

  if (force) drawPortal();
  else drawSplash("Conectando no Wi-Fi…");

  bool ok = force ? wm.startConfigPortal(AP_NAME) : wm.autoConnect(AP_NAME);
  if (!ok) {
    // portal aberto: espera salvar a rede, tocar em Cancelar/Sem Wi-Fi ou o tempo acabar
    uint32_t t0 = millis(), limit = (force ? 300 : 180) * 1000UL;
    while (true) {
      if (wm.process()) { ok = true; break; }
      int x, y;
      if (getTouch(x, y) && hit(bPortalCancel, x, y)) break;
      if (millis() - t0 > limit) break;
      delay(5);
    }
    if (!ok) {
      wm.stopConfigPortal();
      WiFi.mode(WIFI_STA);
      WiFi.begin();  // volta para o Wi-Fi salvo (se houver)
    }
  }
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
  if (!smOk) { showMsg("Sem Spoolman", "Não consegui falar com o Spoolman.\nConfira o Wi-Fi em Ajustes.", M_HOME); return; }
  busy("Buscando o rolo…");
  if (id && loadSpool(id)) { enter(M_SPOOL); return; }
  int found = findSpoolByUid(curUidHex);
  if (found > 0 && loadSpool(found)) { enter(M_SPOOL); return; }
  if (found < 0) { showMsg("Erro", "Falha ao consultar o Spoolman.", M_HOME); return; }
  // tag nova
  busy("Carregando filamentos…");
  if (!loadFilaments()) { showMsg("Erro", "Falha ao ler os filamentos.", M_HOME); return; }
  startPick(false);
  enter(M_PICK);
}

void doCreate() {
  const Fil &f = fils[pickedFil];
  if (!scaleReady()) { showMsg("Balança", "Calibre a balança antes\n(Ajustes > Calibrar).", M_HOME); return; }
  if (!tagPresent) { showMsg("Tag", "Encoste a tag e toque\nem Criar rolo de novo.", M_CONFIRM); return; }
  busy("Criando no Spoolman…");
  int id = createSpool(f, filamentGrams(f.tare));
  if (!id) { showMsg("Erro", "O Spoolman recusou o rolo.", M_HOME); return; }
  busy("Gravando a tag…");
  String err;
  bool ok = writeOpenSpool(openSpoolJson(f, id, true), err);
  if (!ok && err == "Nao cabe na tag") ok = writeOpenSpool(openSpoolJson(f, id, false), err);
  if (!ok) {
    showMsg("Tag não gravada", "Rolo #" + String(id) + " criado, mas a tag\nnão foi gravada (" + err + ").\nEle será achado pelo UID.", M_SPOOL);
    return;
  }
  enter(M_SPOOL);
}

void openEmptySpool() {
  if (!smOk) checkSpoolman();
  if (!smOk) { showMsg("Sem Spoolman", "Não consegui falar com o Spoolman.\nConfira o Wi-Fi em Ajustes.", M_SETTINGS); return; }
  busy("Carregando filamentos…");
  if (!loadFilaments()) { showMsg("Erro", "Falha ao ler os filamentos.", M_SETTINGS); return; }
  startPick(true);
  enter(M_PICK);
}

void doSaveEmpty(bool wholeVendor) {
  Fil &f = fils[pickedFil];
  if (!scaleReady()) { showMsg("Balança", "Calibre a balança antes\n(Ajustes > Calibrar).", M_TARE); return; }
  float g = grams();
  if (g < 5) { showMsg("Carretel", "Coloque o carretel vazio\nna balança e toque de novo.", M_TARE); return; }
  if (wholeVendor && !f.vendorId) return;
  busy("Salvando no Spoolman…");
  int n = saveEmptySpool(f, g, wholeVendor);
  if (n < 0) { showMsg("Erro", "O Spoolman recusou o peso.", M_TARE); return; }
  String where = wholeVendor ? "na marca " + f.vendor : String("no filamento");
  showMsg("Carretel salvo", f.vendor + " " + f.material + " " + f.name + "\n" + String(lroundf(g)) + " g " + where +
          (n ? "\n" + String(n) + (n == 1 ? " rolo atualizado." : " rolos atualizados.") : String("")), M_SETTINGS);
}

void doSaveWeight() {
  if (!scaleReady()) return;
  float g = filamentGrams(spool.tare);
  busy("Salvando peso…");
  if (!patchSpool(spool.id, "{\"remaining_weight\":" + String(lroundf(g)) + "}"))
    showMsg("Erro", "Não consegui salvar o peso.", M_SPOOL);
  else enter(M_SPOOL);
}

void doPlace(int i) {
  busy("Salvando local…");
  vacate(PLACES[i].location);
  String body = String("{\"location\":\"") + PLACES[i].location + "\"";
  if (scaleReady() && grams() > spool.tare + 5) body += ",\"remaining_weight\":" + String(lroundf(filamentGrams(spool.tare)));
  body += "}";
  if (!patchSpool(spool.id, body)) { showMsg("Erro", "Não consegui salvar o local.", M_SPOOL); return; }
  enter(M_SPOOL);
}

// ======================================================================
// toque
// ======================================================================
void handleTouch() {
  int x, y;
  if (!getTouch(x, y)) return;

  switch (mode) {
    case M_HOME:
      if (hit(bTara, x, y)) { offsetRaw = rawAvg; savePrefs(); resetStable(); lastShownGrams = LONG_MIN; }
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
      int pages = pickPages(), per = pickPer();
      if (hit(bCancelMid, x, y)) pickBack();
      else if (pages > 1 && hit(bPrev, x, y)) { pickPage = (pickPage + pages - 1) % pages; drawPick(); }
      else if (pages > 1 && hit(bNext, x, y)) { pickPage = (pickPage + 1) % pages; drawPick(); }
      else {
        for (int k = 0; k < per; k++) {
          int i = pickPage * per + k;
          if (i < nPick && hit(pickRect(k), x, y)) { pickChoose(i); break; }
        }
      }
      break;
    }
    case M_CONFIRM:
      if (hit(bCancel, x, y)) enter(M_HOME);
      else if (hit(bOk, x, y)) doCreate();
      break;
    case M_SETTINGS:
      if (hit(bSetBack, x, y)) enter(M_HOME);
      else if (hit(bCal, x, y)) enter(M_CAL1);
      else if (hit(bEmpty, x, y)) openEmptySpool();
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
      if (d) { calRefGrams = constrain(calRefGrams + d, 10, 5000); drawCalValue(); }
      else if (hit(bCancel, x, y)) { loadPrefs(); enter(M_SETTINGS); }
      else if (hit(bCalSave, x, y)) {
        long delta = rawAvg - offsetRaw;
        if (labs(delta) > 50) { factor = (float)delta / calRefGrams; savePrefs(); }
        resetStable();
        enter(M_HOME);
      }
      break;
    }
    case M_MSG:
      if (hit(bMsgOk, x, y)) enter(msgBack);
      break;
    case M_TARE:
      if (hit(bBack, x, y)) enter(M_PICK);
      else if (hit(bTareVendor, x, y)) doSaveEmpty(true);
      else if (hit(bTareSave, x, y)) doSaveEmpty(false);
      break;
  }
}

// ======================================================================
// NFC polling
// ======================================================================
// Liga o PN532. Se ele ficou travado (ex.: a CYD reiniciou no meio de uma leitura e o
// leitor continuou ligado segurando o SDA), 9 pulsos no SCL liberam o barramento.
bool nfcInit() {
  Wire.end();
  pinMode(PIN_NFC_SDA, INPUT_PULLUP);
  pinMode(PIN_NFC_SCL, OUTPUT_OPEN_DRAIN);
  for (int i = 0; i < 9; i++) {
    digitalWrite(PIN_NFC_SCL, LOW);
    delayMicroseconds(5);
    digitalWrite(PIN_NFC_SCL, HIGH);
    delayMicroseconds(5);
  }
  Wire.begin(PIN_NFC_SDA, PIN_NFC_SCL);
  nfc.begin();
  for (int i = 0; i < 3; i++) {
    if (nfc.getFirmwareVersion()) { nfc.SAMConfig(); return true; }
    delay(100);
  }
  return false;
}

uint32_t lastNfcCheck = 0;

// confere de tempos em tempos se o leitor responde; se nao, tenta religar
void checkNfc() {
  if (tagPresent || !(mode == M_HOME || mode == M_SETTINGS)) return;
  if (millis() - lastNfcCheck < (nfcOk ? 15000UL : 5000UL)) return;
  lastNfcCheck = millis();
  bool before = nfcOk;
  if (nfcOk) nfcOk = nfc.getFirmwareVersion() != 0;
  if (!nfcOk) nfcOk = nfcInit();
  if (before != nfcOk && mode == M_HOME) drawHome();
}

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
  if (mode == M_HOME || mode == M_SPOOL || (mode == M_PICK && !pickForTare)) onTag();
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

  nfcOk = nfcInit();

  scale.begin(PIN_HX_DT, PIN_HX_SCK);

  WiFi.mode(WIFI_STA);
  wifiPortal(false);
  lastSmCheck = millis();
  enter(M_HOME);
}

void loop() {
  pollScale();
  pollNfc();
  checkNfc();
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
    long g = scaleReady() ? shownGrams(0) : (scaleAlive() ? -999999 : -999998);
    if (g != lastShownGrams) {
      lastShownGrams = g;
      if (mode == M_HOME) drawWeight(10, 62, 300, AC, 0);
      if (mode == M_SPOOL) drawWeight(12, 104, 296, AL, spool.tare);
      if (mode == M_CONFIRM) drawWeight(12, 104, 296, AL, fils[pickedFil].tare);
      if (mode == M_TARE) drawWeight(12, 104, 296, AL, 0);
    }
  }
}
