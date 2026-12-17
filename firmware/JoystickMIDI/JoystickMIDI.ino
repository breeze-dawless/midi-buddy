// =====================================================================
//  Joystick -> USB-MIDI   (Adafruit Feather RP2040 with USB Type A Host)
//  Version 5: spielt die Presets aus MIDI-Buddy
//  (neu in 5: Tasten und Hat-Richtungen mit bis zu 4 Zielen)
//
//  Der Joystick steckt in der USB-A-Buchse (Host, Core 1),
//  die USB-C-Buchse meldet sich als USB-MIDI-Geraet "Joystick MIDI" (Core 0).
//  Die Presets kommen per SysEx aus dem Uebersetzer (Knopf "Feather" ->
//  "Auf Feather uebertragen") und liegen dauerhaft im Flash (LittleFS).
//  Alles, was der Uebersetzer kann, kann der Feather auch: Bausteine, bis zu
//  4 Ziele pro Achse und pro Taste, CC-/Note-Schalter, Pitchbend, Aftertouch, gezeichnete
//  Kurven, Ebenen (Achsen umschalten), alle Tastenfunktionen und 128 Presets.
//
//  Preset wechseln: Taste mit "Preset waehlen" oder Programmwechsel 0..127
//  (bei manchen Geraeten als 1..128 angezeigt). Die rote LED blinkt danach
//  die Preset-Nummer: erst lange Blinker fuer die Zehner, dann kurze fuer die
//  Einer (Preset 23 = 2 lang, 3 kurz; Preset 30 = 3 lang).
//
//  Arduino-IDE (Tools):
//    Board:      "Adafruit Feather RP2040 USB Host"
//    CPU Speed:  120 MHz   (Pflicht fuer USB-Host!)
//    USB Stack:  "Adafruit TinyUSB"
//    Flash Size: "8MB (Sketch: 7MB, FS: 1MB)"   (Pflicht: Speicher fuer die Presets)
//    Boardverwalter-URL:
//      https://github.com/earlephilhower/arduino-pico/releases/download/global/package_rp2040_index.json
//    Bibliotheken: "Pico PIO USB" (sekigon), "MIDI Library" (FortySevenEffects).
//    "Adafruit TinyUSB Library" NICHT extra installieren, sie steckt im Board-Paket.
// =====================================================================

#include <Arduino.h>
#include <LittleFS.h>
#include "pio_usb.h"
#include "Adafruit_TinyUSB.h"
#include <MIDI.h>
#include "pico/mutex.h"
#include <math.h>

// ---------------------------------------------------------------------
// 1 = Feather meldet sich NUR als MIDI-Geraet (empfohlen fuer Synthesizer und Grooveboxen mit USB-Host).
//     Neues Hochladen dann: BOOT-Taste halten, RESET druecken, BOOT loslassen,
//     in der IDE den Port "UF2" waehlen.
// 0 = MIDI + serielle Schnittstelle (bequemer beim Entwickeln).
// ---------------------------------------------------------------------
#define MIDI_ONLY_USB 1

#define FW_VERSION 5
#define NUM_PRESETS 128

#ifndef PIN_USB_HOST_DP
#define PIN_USB_HOST_DP 16
#endif
#ifndef PIN_5V_EN
#define PIN_5V_EN 18
#endif
#ifndef PIN_5V_EN_STATE
#define PIN_5V_EN_STATE 1
#endif
#ifndef LED_BUILTIN
#define LED_BUILTIN 13
#endif

const uint8_t MAX_AXES = 8;
const uint8_t MAX_BUTTONS = 32;

// ======================= Typen =======================================
// Alle Typen stehen vor der ersten Funktion: Die Arduino-IDE setzt dort
// automatisch Funktionsdeklarationen ein, und die brauchen diese Typen.

struct Field {
  uint8_t reportId;
  uint16_t bitOffset;
  uint8_t bitSize;
  int32_t lmin, lmax;
  uint8_t kind;  // Achse: Achsentyp (siehe axisKind); Taste: Tastennummer - 1
};

struct Layout {
  bool usesReportId;
  uint8_t numAxes;
  Field axes[MAX_AXES];
  uint8_t numButtons;
  Field buttons[MAX_BUTTONS];
  bool hasHat;
  Field hat;
};

struct JoyState {
  bool connected;
  uint16_t vid, pid;
  uint16_t axes[MAX_AXES];  // normiert 0..16383
  uint32_t buttons;
  int8_t hat;               // -1 = Mitte, 0..7 = N, NO, O, SO, S, SW, W, NW
  uint32_t seq;             // zaehlt bei jeder Aenderung hoch
  uint32_t layoutSeq;       // zaehlt bei Ein-/Ausstecken hoch
};

// ======================= ENGINE BEGIN =================================
// Die Logik des Uebersetzers (Joystick-MIDI-Uebersetzer.html), Schritt fuer
// Schritt nach C++ uebertragen. Dieser Teil kennt kein Arduino: Er bekommt die
// Joystick-Werte und sendet ueber engineEmit(). So laesst er sich auch auf dem
// PC testen und mit dem Uebersetzer vergleichen.

#define E_MAX_BLOCKS 48
#define E_TGT_POOL 192
#define E_MAX_PTS 48
#define E_HYST_STEP 0.6   // Hysterese in CC-Stufen (gleich wie im Uebersetzer)
#define E_HYST_PB 16      // Hysterese fuer Pitchbend
#define E_BACKLASH 96     // Rauschfilter: Richtungswechsel einer Achse erst ab 96 von 16383
#define E_LAYERS 8          // Ebenen 1..8 (0 = Grundebene)
#define E_MAX_TGT 4
#define E_MAX_BX 3          // weitere Ziele einer Taste (Ziel 2-4, nur MIDI)
#define E_BLOB_MAX 16384

// Ziel-Typen (wie TARGET_TYPES im Uebersetzer)
enum : uint8_t { T_OFF = 0, T_CC = 1, T_SW = 2, T_PB = 3, T_AT = 4, T_PC = 5, T_NOTE = 6, T_NSW = 7 };
// Tastenfunktionen (gleiche Nummern wie BT im Uebersetzer)
enum : uint8_t {
  B_NOTE = 0, B_CC_HOLD = 1, B_CC_TOGGLE = 2, B_PC = 3, B_NOTE_TOGGLE = 4, B_INV_TOGGLE = 5, B_INV_HOLD = 6,
  B_LAYER_HOLD = 7, B_LAYER_TOGGLE = 8, B_PRESET = 9, B_CC_STEPS = 10, B_NOTE_SHORT = 11,
  B_MUTE_TOGGLE = 12, B_MUTE_HOLD = 13, B_GATE = 14, B_SEND_ALL = 15
};
enum : uint8_t { SRC_AXIS = 0, SRC_BUTTON = 1, SRC_HAT = 2 };

struct ETarget {
  uint8_t type, ch, num, start, end, mn, mx, offSend;
  uint8_t shape;   // 0 keine Zeichnung, 1 gerade, 2 weich, 3 Stufen
  uint8_t nPts;
  uint8_t px[E_MAX_PTS], py[E_MAX_PTS];
};

// Weiteres Ziel einer Taste (nur MIDI-Nachrichten), mit eigenem Zustand
struct EBtnX {
  uint8_t type, ch, num, val, off, offSend, nSteps, steps[8];
  bool tog; int8_t stepIdx;
  bool noteOn; uint8_t noteCh, noteNum;
  bool shortOn; uint8_t shortCh, shortNum; uint32_t shortOffAt;
};

struct EBlock {
  // Einstellungen
  uint8_t kind, idx, dir;
  bool enabled, axisMode, invert;
  uint8_t deadzone, curve;
  uint16_t calMin, calMax;
  int16_t lStart[E_LAYERS + 1];   // -1 = Ebene nutzt die Grundebene
  uint8_t lCount[E_LAYERS + 1];
  uint8_t bType, bCh, bNum, bVal, bOff, bOffSend;
  int8_t thresh;
  uint8_t ref, nSteps, steps[8];
  uint8_t nX; EBtnX x[E_MAX_BX];   // Ziele 2-4 (ab Format J4)
  // Laufzeit
  bool pressed, tog;
  int8_t stepIdx;
  bool invFlip, muteLatch;
  uint8_t muteHeld, gateHeld;
  int32_t last[E_MAX_TGT];
  bool lastValid[E_MAX_TGT];
  bool btnNoteOn; uint8_t btnNoteCh, btnNoteNum;
  bool swNoteOn[E_MAX_TGT]; uint8_t swNoteCh[E_MAX_TGT], swNoteNum[E_MAX_TGT];
  bool nNoteOn[E_MAX_TGT]; uint8_t nNoteCh[E_MAX_TGT], nNoteNum[E_MAX_TGT]; uint32_t nNoteOffAt[E_MAX_TGT];
  bool shortOn; uint8_t shortCh, shortNum; uint32_t shortOffAt;
};

struct EPreset {
  char name[25];
  uint8_t nBlocks;
  EBlock blocks[E_MAX_BLOCKS];
  uint16_t nTargets;
  ETarget pool[E_TGT_POOL];
};

// Eingaben, nummeriert wie in Chrome: Achse 0..15, Taste 0..31, Hat 0..7 / -1
struct EInputs {
  bool connected;
  int32_t axis[16];      // 0..16383, -1 = nicht vorhanden
  uint32_t buttons;      // Bit n = Taste n gedrueckt
  uint32_t buttonsPresent;
  bool hasHat;
  int8_t hat;
};


// Diagnose: was am USB-Host passiert (Core 1 schreibt, Core 0 sendet es an den Editor)
struct Diag {
  uint8_t devCount;        // angemeldete USB-Geraete
  uint16_t devVid, devPid; // erstes angemeldetes Geraet
  uint8_t hidMounts;       // gemeldete HID-Schnittstellen (gesamt)
  uint8_t hidAddr, hidInst, hidProto;
  uint16_t descLen;        // Laenge der Beschreibung von TinyUSB (0 = zu lang, uebersprungen)
  uint8_t fetchState;      // 0 nicht noetig, 1 angefragt, 2 ok, 3 Fehler, 4 Anfrage abgelehnt
  uint16_t fetchLen;
  uint8_t fetchResult;
  uint8_t pAxes, pButtons, pHat, pRid;  // Ergebnis der Auswertung
  uint8_t verdict;         // 0 noch nichts, 1 Joystick aktiv, 2 kein Joystick (keine Achsen/Tasten)
  uint32_t reports;
  uint8_t lastLen;
  uint8_t lastRep[12];
};

// Gemeinsam genutzt von Core 0 und Core 1
auto_init_mutex(joyMutex);
Diag diagShared;
Layout layoutShared;
JoyState stateShared;


// Achsentyp: 0..8 = X,Y,Z,Rx,Ry,Rz,Slider,Dial,Wheel; 9 = Rudder; 10 = Throttle; 11 = andere
static int axisKind(uint16_t page, uint16_t usage) {
  if (page == 0x01 && usage >= 0x30 && usage <= 0x38) return usage - 0x30;
  if (page == 0x02) {
    if (usage == 0xBA) return 9;
    if (usage == 0xBB) return 10;
    if (usage >= 0xB0 && usage <= 0xC8) return 11;
  }
  return -1;
}

static void addField(Layout& L, uint16_t page, uint16_t usage, uint8_t rid,
                     uint16_t off, uint8_t size, int32_t lmin, int32_t lmax) {
  Field f = { rid, off, size, lmin, lmax, 0 };
  int k = axisKind(page, usage);
  if (k >= 0) {
    if (L.numAxes < MAX_AXES) { f.kind = (uint8_t)k; L.axes[L.numAxes++] = f; }
  } else if (page == 0x01 && usage == 0x39) {
    if (!L.hasHat) { L.hat = f; L.hasHat = true; }
  } else if (page == 0x09) {
    // kind = Tastennummer - 1, so wie Chrome die Tasten zaehlt
    if (L.numButtons < MAX_BUTTONS) { f.kind = (uint8_t)(usage >= 1 && usage <= 255 ? usage - 1 : L.numButtons); L.buttons[L.numButtons++] = f; }
  }
}

static void parseDescriptor(const uint8_t* d, uint16_t len, Layout& L) {
  memset(&L, 0, sizeof(L));
  struct Glob { uint16_t page; int32_t lmin; int32_t lmax; uint32_t lmaxRaw; uint8_t lmaxSize; uint32_t size, count; uint8_t rid; };
  Glob g; memset(&g, 0, sizeof(g));
  Glob stack[4]; uint8_t sp = 0;
  uint32_t usages[32]; uint8_t nUsages = 0;
  uint32_t uMin = 0, uMax = 0; bool haveMin = false, haveMax = false;
  static uint16_t bitOff[256];
  memset(bitOff, 0, sizeof(bitOff));

  uint16_t pos = 0;
  while (pos < len) {
    uint8_t prefix = d[pos++];
    if (prefix == 0xFE) {  // langes Item, ueberspringen
      if (pos + 1 >= len) break;
      uint8_t sz = d[pos];
      pos += 2 + sz;
      continue;
    }
    uint8_t size = prefix & 3; if (size == 3) size = 4;
    uint8_t type = (prefix >> 2) & 3;
    uint8_t tag = prefix >> 4;
    if (pos + size > len) break;
    uint32_t u = 0;
    for (uint8_t k = 0; k < size; k++) u |= (uint32_t)d[pos + k] << (8 * k);
    int32_t s = (int32_t)u;
    if (size == 1) s = (int8_t)u; else if (size == 2) s = (int16_t)u;
    pos += size;

    if (type == 1) {  // Global
      switch (tag) {
        case 0: g.page = (uint16_t)u; break;
        case 1: g.lmin = s; break;
        case 2: g.lmax = s; g.lmaxRaw = u; g.lmaxSize = size; break;
        case 7: g.size = u; break;
        case 8: g.rid = (uint8_t)u; L.usesReportId = true; break;
        case 9: g.count = u; break;
        case 10: if (sp < 4) stack[sp++] = g; break;
        case 11: if (sp > 0) g = stack[--sp]; break;
      }
    } else if (type == 2) {  // Local
      uint32_t full = (size == 4) ? u : (((uint32_t)g.page << 16) | u);
      switch (tag) {
        case 0: if (nUsages < 32) usages[nUsages++] = full; break;
        case 1: uMin = full; haveMin = true; break;
        case 2: uMax = full; haveMax = true; break;
      }
    } else if (type == 0) {  // Main
      if (tag == 8) {  // Input
        bool isConst = u & 0x01;
        bool isVar = u & 0x02;
        int32_t lmax = g.lmax;
        if (g.lmin >= 0 && lmax < 0) lmax = (int32_t)g.lmaxRaw;  // unsigned gemeint
        uint16_t& off = bitOff[g.rid];
        for (uint32_t n = 0; n < g.count; n++) {
          if (!isConst && isVar && g.size > 0 && g.size <= 32) {
            uint32_t full = 0; bool have = false;
            if (n < nUsages) { full = usages[n]; have = true; }
            else if (haveMin && haveMax && uMin + n <= uMax) { full = uMin + n; have = true; }
            else if (nUsages > 0) { full = usages[nUsages - 1]; have = true; }
            if (have) addField(L, full >> 16, full & 0xFFFF, g.rid, off, (uint8_t)g.size, g.lmin, lmax);
          }
          off += g.size;
        }
      }
      // Lokale Items gelten nur bis zum naechsten Main-Item
      nUsages = 0; haveMin = haveMax = false; uMin = uMax = 0;
    }
  }
}

static int32_t readField(const uint8_t* buf, uint16_t len, const Field& f) {
  uint32_t v = 0;
  for (uint8_t b = 0; b < f.bitSize && b < 32; b++) {
    uint16_t bit = f.bitOffset + b;
    uint16_t byteIdx = bit >> 3;
    if (byteIdx >= len) break;
    if (buf[byteIdx] & (1 << (bit & 7))) v |= (1UL << b);
  }
  if (f.lmin < 0 && f.bitSize < 32 && (v & (1UL << (f.bitSize - 1)))) {
    v |= ~((1UL << f.bitSize) - 1);  // Vorzeichen erweitern
  }
  return (int32_t)v;
}


// Wird vom Rest der Firmware (oder vom Test) bereitgestellt
void engineEmit(uint8_t status, uint8_t d1, uint8_t d2, uint8_t len);
uint32_t engineNow();
void enginePresetRequest(uint8_t slot);   // Taste "Preset waehlen"

static EPreset ep;              // aktives Preset
static EInputs ein;             // aktuelle Eingaben
static uint8_t eHeld[8]; static uint8_t eHeldN = 0;
static uint8_t eLatched = 0, eActiveLayer = 0;
static bool eSendAllPending = false;

// ---------- Blob lesen (Format siehe packFeatherPreset im Uebersetzer) ----------
struct EReader {
  const uint8_t* d; uint16_t n, p; bool ok;
  uint8_t u8() { if (p >= n) { ok = false; return 0; } return d[p++]; }
  uint16_t u16() { uint16_t a = u8(); return a | ((uint16_t)u8() << 8); }
};

bool engineParse(const uint8_t* d, uint16_t n, EPreset& P) {
  memset(&P, 0, sizeof(P));
  EReader r = { d, n, 0, true };
  if (r.u8() != 'J') return false;
  uint8_t fmt = r.u8();
  if (fmt != '3' && fmt != '4') return false;   // J4: Tasten mit weiteren Zielen
  uint8_t nl = r.u8();
  for (uint8_t i = 0; i < nl; i++) { uint8_t c = r.u8(); if (i < 24) P.name[i] = (char)c; }
  uint8_t nb = r.u8();
  if (nb > E_MAX_BLOCKS) return false;
  for (uint8_t bi = 0; bi < nb && r.ok; bi++) {
    EBlock& b = P.blocks[bi];
    b.kind = r.u8(); b.idx = r.u8(); b.dir = r.u8();
    uint8_t fl = r.u8();
    b.enabled = fl & 1; b.axisMode = fl & 2; b.invert = fl & 4;
    b.deadzone = r.u8(); b.curve = r.u8();
    b.calMin = r.u16(); b.calMax = r.u16();
    for (uint8_t l = 0; l <= E_LAYERS; l++) { b.lStart[l] = -1; b.lCount[l] = 0; }
    b.ref = 255;
    if (b.axisMode) {
      uint16_t mask = r.u16();
      for (uint8_t l = 0; l <= E_LAYERS; l++) {
        if (!(mask & (1u << l))) continue;
        uint8_t nt = r.u8();
        if (nt > E_MAX_TGT || P.nTargets + nt > E_TGT_POOL) return false;
        b.lStart[l] = (int16_t)P.nTargets; b.lCount[l] = nt;
        for (uint8_t k = 0; k < nt; k++) {
          ETarget& t = P.pool[P.nTargets++];
          t.type = r.u8(); t.ch = r.u8() & 15; t.num = r.u8() & 127; t.start = r.u8(); t.end = r.u8();
          t.mn = r.u8(); t.mx = r.u8(); t.offSend = r.u8(); t.shape = r.u8(); t.nPts = r.u8();
          if (t.nPts > E_MAX_PTS) return false;
          for (uint8_t q = 0; q < t.nPts; q++) { t.px[q] = r.u8(); t.py[q] = r.u8(); }
        }
      }
      if (b.lStart[0] < 0) { b.lStart[0] = (int16_t)P.nTargets; b.lCount[0] = 0; }
    } else {
      b.bType = r.u8(); b.bCh = r.u8() & 15; b.bNum = r.u8() & 127; b.bVal = r.u8(); b.bOff = r.u8();
      b.bOffSend = r.u8(); b.thresh = (int8_t)r.u8(); b.ref = r.u8(); b.nSteps = r.u8();
      if (b.nSteps > 8) return false;
      for (uint8_t q = 0; q < b.nSteps; q++) b.steps[q] = r.u8();
      if (fmt == '4') {
        b.nX = r.u8();
        if (b.nX > E_MAX_BX) return false;
        for (uint8_t k = 0; k < b.nX; k++) {
          EBtnX& x = b.x[k];
          x.type = r.u8(); x.ch = r.u8() & 15; x.num = r.u8() & 127; x.val = r.u8(); x.off = r.u8();
          x.offSend = r.u8(); x.nSteps = r.u8();
          if (x.nSteps > 8) return false;
          for (uint8_t q = 0; q < x.nSteps; q++) x.steps[q] = r.u8();
        }
      }
    }
  }
  P.nBlocks = nb;
  return r.ok;
}

// Werkseinstellung, wenn noch nichts uebertragen wurde: wie im Uebersetzer
// (Achsen CC 20, 21 ..., Hat Noten 60..67, Tasten Noten 36, 37 ... auf Kanal 1)
void engineDefault(EPreset& P, uint8_t slot, const EInputs& in) {
  memset(&P, 0, sizeof(P));
  snprintf(P.name, sizeof(P.name), "Preset %u", slot + 1);
  uint8_t nAx = 0, nBt = 0;
  auto add = [&](uint8_t kind, uint8_t idx, uint8_t dir) -> EBlock* {
    if (P.nBlocks >= E_MAX_BLOCKS) return nullptr;
    EBlock& b = P.blocks[P.nBlocks++];
    b.kind = kind; b.idx = idx; b.dir = dir; b.enabled = true; b.calMin = 0; b.calMax = 16383; b.ref = 255;
    for (uint8_t l = 0; l <= E_LAYERS; l++) { b.lStart[l] = -1; b.lCount[l] = 0; }
    return &b;
  };
  for (uint8_t i = 0; i < 16; i++) {
    if (in.axis[i] < 0) continue;
    EBlock* b = add(SRC_AXIS, i, 0); if (!b) break;
    b->axisMode = true;
    if (P.nTargets < E_TGT_POOL) {
      ETarget& t = P.pool[P.nTargets];
      memset(&t, 0, sizeof(t));
      t.type = T_CC; t.num = (uint8_t)(20 + nAx < 119 ? 20 + nAx : 119); t.start = 0; t.end = 127; t.mn = 0; t.mx = 127; t.offSend = 1;
      b->lStart[0] = (int16_t)P.nTargets++; b->lCount[0] = 1;
    }
    nAx++;
  }
  if (in.hasHat) for (uint8_t d = 0; d < 8; d++) {
    EBlock* b = add(SRC_HAT, 0, d); if (!b) break;
    b->bType = B_NOTE; b->bNum = 60 + d; b->bVal = 127; b->bOffSend = 1; b->thresh = 50;
  }
  for (uint8_t i = 0; i < 32; i++) {
    if (!(in.buttonsPresent & (1UL << i))) continue;
    EBlock* b = add(SRC_BUTTON, i, 0); if (!b) break;
    b->bType = B_NOTE; b->bNum = (uint8_t)(36 + nBt < 127 ? 36 + nBt : 127); b->bVal = 127; b->bOffSend = 1; b->thresh = 50;
    nBt++;
  }
}

// ---------- Umrechnung (wie im Uebersetzer) ----------
static inline double jsRound(double x) { return floor(x + 0.5); }
static inline int32_t pos14(uint8_t p) { return p >= 127 ? 16383 : (int32_t)p * 128; }

static int32_t shapeAxis(int32_t raw, const EBlock& a) {
  int32_t lo = a.calMin, hi = a.calMax;
  if (hi - lo < 64) { lo = 0; hi = 16383; }
  int32_t v = (int32_t)(((int64_t)(raw - lo) * 16383) / (hi - lo));   // wie Math.trunc
  if (v < 0) v = 0; if (v > 16383) v = 16383;
  if (a.invert ^ a.invFlip) v = 16383 - v;
  if (a.deadzone > 0) {
    int32_t dz = (int32_t)(8192 * a.deadzone / 100);
    int32_t c = v - 8192;
    if (c > -dz && c < dz) c = 0;
    else if (c > 0) c = (int32_t)((int64_t)(c - dz) * 8191 / (8191 - dz));
    else c = (int32_t)((int64_t)(c + dz) * 8192 / (8192 - dz));
    v = 8192 + c; if (v < 0) v = 0; if (v > 16383) v = 16383;
  }
  if (a.curve) {
    double c = (v - 8192) / 8192.0, m = fabs(c), s = (c > 0) - (c < 0);
    double r = a.curve == 1 ? m * m : 1 - (1 - m) * (1 - m);
    double w = jsRound(8192 + s * r * 8192);
    v = (int32_t)(w < 0 ? 0 : (w > 16383 ? 16383 : w));
  }
  return v;
}

static inline bool isSwitchT(const ETarget& t) { return t.type == T_SW || t.type == T_NSW; }
static inline bool hasCurve(const ETarget& t) { return t.shape && t.nPts >= 2 && !isSwitchT(t); }

static double curveY(const ETarget& t, double x) {
  if (x <= t.px[0]) return t.py[0];
  if (x >= t.px[t.nPts - 1]) return t.py[t.nPts - 1];
  uint8_t i = 0;
  while (i < t.nPts - 2 && x >= t.px[i + 1]) i++;
  double x0 = t.px[i], y0 = t.py[i], x1 = t.px[i + 1], y1 = t.py[i + 1];
  if (t.shape == 3) return y0;
  double u = x1 > x0 ? (x - x0) / (x1 - x0) : 1;
  if (t.shape == 2) u = u * u * (3 - 2 * u);
  return y0 + (y1 - y0) * u;
}

static double wayT(int32_t v, const ETarget& t) {
  int32_t s = pos14(t.start), e = pos14(t.end);
  if (s == e) return v >= s ? 1 : 0;
  double x = (double)(v - s) / (double)(e - s);
  return x < 0 ? 0 : (x > 1 ? 1 : x);
}

static bool swIn(int32_t v, const ETarget& t, bool wasIn) {
  int32_t lo = pos14(t.start < t.end ? t.start : t.end), hi = pos14(t.start > t.end ? t.start : t.end), m = wasIn ? 250 : 0;
  return v >= lo - m && v <= hi + m;
}

static double targetF(int32_t v, const ETarget& t) {
  if (isSwitchT(t)) return swIn(v, t, false) ? t.mx : t.mn;
  if (hasCurve(t)) { double x = v / 128.0; return curveY(t, x > 127 ? 127 : x); }
  return t.mn + (double)(t.mx - t.mn) * wayT(v, t);
}

static int32_t targetValue(const ETarget& t, double f, int32_t v) {
  if (isSwitchT(t)) return swIn(v, t, false) ? 1 : 0;
  if (t.type == T_PB) { double b = jsRound(f * 129); return (int32_t)(b < 0 ? 0 : (b > 16383 ? 16383 : b)); }
  double o = jsRound(f); return (int32_t)(o < 0 ? 0 : (o > 127 ? 127 : o));
}

static inline uint8_t tgtCount(const EBlock& b, uint8_t l) { return b.lStart[l] >= 0 ? b.lCount[l] : b.lCount[0]; }
static inline ETarget& tgt(EBlock& b, uint8_t l, uint8_t k) { int16_t s = b.lStart[l] >= 0 ? b.lStart[l] : b.lStart[0]; return ep.pool[s + k]; }

// ---------- Quellen ----------
static int32_t srcRaw(const EBlock& b) {
  if (!ein.connected) return -1;
  if (b.kind == SRC_AXIS) return b.idx < 16 ? ein.axis[b.idx] : -1;
  if (b.kind == SRC_BUTTON) {
    if (b.idx >= 32 || !(ein.buttonsPresent & (1UL << b.idx))) return -1;
    return (ein.buttons >> b.idx) & 1 ? 16383 : 0;
  }
  return -1;
}
static bool srcPressed(EBlock& b) {
  if (!ein.connected) return false;
  if (b.kind == SRC_BUTTON) return b.idx < 32 && ((ein.buttons >> b.idx) & 1);
  if (b.kind == SRC_HAT) return b.idx == 0 && ein.hasHat && ein.hat == (int8_t)b.dir;
  int32_t raw = srcRaw(b);
  if (raw < 0) return false;
  double pct = (shapeAxis(raw, b) - 8192) / 8192.0 * 100, thr = b.thresh, m = b.pressed ? 3 : 0;
  return thr >= 0 ? pct >= thr - m : pct <= thr + m;
}
static inline bool isActive(const EBlock& b) { return b.enabled; }

// ---------- Senden ----------
static void emit3(uint8_t st, uint8_t a, uint8_t b) { engineEmit(st, a, b, 3); }
static void emit2(uint8_t st, uint8_t a) { engineEmit(st, a, 0, 2); }

static int32_t sendTarget(EBlock& b, uint8_t k, const ETarget& t, double f) {
  uint8_t ch = t.ch & 15;
  double r = jsRound(f); int32_t o = (int32_t)(r < 0 ? 0 : (r > 127 ? 127 : r));
  switch (t.type) {
    case T_CC: emit3(0xB0 | ch, t.num & 127, o); return o;
    case T_AT: emit2(0xD0 | ch, o); return o;
    case T_PC: emit2(0xC0 | ch, o); return o;
    case T_PB: { double q = jsRound(f * 129); int32_t v = (int32_t)(q < 0 ? 0 : (q > 16383 ? 16383 : q)); emit3(0xE0 | ch, v & 127, v >> 7); return v; }
    case T_NOTE:
      // wie MidiCtrl-02: Velocity 100, eine neue Note beendet die vorige, Ende 0,3 s nach der letzten Aenderung
      if (b.nNoteOn[k]) emit3(0x80 | b.nNoteCh[k], b.nNoteNum[k], 0);
      emit3(0x90 | ch, o, 100);
      b.nNoteOn[k] = true; b.nNoteCh[k] = ch; b.nNoteNum[k] = o; b.nNoteOffAt[k] = engineNow() + 300;
      return o;
  }
  return o;
}

static void sendSwitch(EBlock& b, uint8_t k, const ETarget& t, bool on) {
  uint8_t ch = t.ch & 15, n = t.num & 127;
  if (t.type == T_SW) { if (on || t.offSend) emit3(0xB0 | ch, n, (on ? t.mx : t.mn) & 127); return; }
  if (b.swNoteOn[k]) { emit3(0x80 | b.swNoteCh[k], b.swNoteNum[k], 0); b.swNoteOn[k] = false; }
  if (on) { emit3(0x90 | ch, n, (t.mx < 1 ? 1 : t.mx) & 127); b.swNoteOn[k] = true; b.swNoteCh[k] = ch; b.swNoteNum[k] = n; }
}
static void swNotesOffBlock(EBlock& b) {
  for (uint8_t k = 0; k < E_MAX_TGT; k++) if (b.swNoteOn[k]) { emit3(0x80 | b.swNoteCh[k], b.swNoteNum[k], 0); b.swNoteOn[k] = false; }
}
static void swNotesOffAll() { for (uint8_t i = 0; i < ep.nBlocks; i++) swNotesOffBlock(ep.blocks[i]); }

// ---------- Achsen steuern ----------
static bool axisMuted(const EBlock& b) { return b.muteLatch || b.muteHeld > 0; }
static bool hasGate(uint8_t id) {
  for (uint8_t i = 0; i < ep.nBlocks; i++) { const EBlock& x = ep.blocks[i]; if (isActive(x) && !x.axisMode && x.bType == B_GATE && x.ref == id) return true; }
  return false;
}
static bool axisGated(uint8_t id) { return hasGate(id) && !(ep.blocks[id].gateHeld > 0); }

static void baseBlock(EBlock& b, bool notesOff) {
  if (notesOff) swNotesOffBlock(b);
  for (uint8_t k = 0; k < E_MAX_TGT; k++) b.lastValid[k] = false;
  int32_t raw = srcRaw(b);
  if (raw < 0 || !b.axisMode) return;
  int32_t v = shapeAxis(raw, b);
  uint8_t n = tgtCount(b, eActiveLayer);
  for (uint8_t k = 0; k < n && k < E_MAX_TGT; k++) {
    ETarget& t = tgt(b, eActiveLayer, k);
    b.last[k] = targetValue(t, targetF(v, t), v); b.lastValid[k] = true;
  }
}
static void baseline() {
  swNotesOffAll();
  for (uint8_t i = 0; i < ep.nBlocks; i++) if (ep.blocks[i].axisMode) baseBlock(ep.blocks[i], false);
}

static void sendAxis(EBlock& b) {
  int32_t raw = srcRaw(b);
  if (!isActive(b) || !b.axisMode || raw < 0) return;
  int32_t v = shapeAxis(raw, b);
  uint8_t n = tgtCount(b, eActiveLayer);
  for (uint8_t k = 0; k < n && k < E_MAX_TGT; k++) {
    ETarget& t = tgt(b, eActiveLayer, k);
    if (t.type == T_OFF || t.type == T_NOTE || t.type == T_NSW) continue;
    if (t.type == T_SW) sendSwitch(b, k, t, swIn(v, t, false));
    else sendTarget(b, k, t, targetF(v, t));
  }
}
static void muteChanged(uint8_t id, bool was) {
  EBlock& b = ep.blocks[id];
  if (axisMuted(b) == was) return;
  if (axisMuted(b)) {
    uint8_t n = tgtCount(b, eActiveLayer);
    for (uint8_t k = 0; k < n && k < E_MAX_TGT; k++) {
      ETarget& t = tgt(b, eActiveLayer, k);
      if (t.type == T_OFF || t.type == T_NOTE || t.type == T_PC) continue;
      if (isSwitchT(t)) sendSwitch(b, k, t, false);
      else sendTarget(b, k, t, t.mn);
    }
  } else sendAxis(b);
  baseBlock(b, true);
}

static void updateLayer() {
  uint8_t l = eHeldN ? eHeld[eHeldN - 1] : eLatched;
  if (l == eActiveLayer) return;
  eActiveLayer = l;
  baseline();   // kein Sprung: neue Ziele senden erst, wenn die Achse bewegt wird
}

static void btnNoteOff(EBlock& b, int16_t ch, int16_t n) {
  if (b.btnNoteOn) { emit3(0x80 | b.btnNoteCh, b.btnNoteNum, 0); b.btnNoteOn = false; }
  else if (ch >= 0) emit3(0x80 | ch, (uint8_t)n, 0);
}

// Ein weiteres Ziel einer Taste (gleiche Regeln wie Ziel 1, nur MIDI)
static void btnMidiX(EBtnX& x, bool pressed) {
  uint8_t ch = x.ch & 15, n = x.num & 127, vel = (x.val ? x.val : 1) & 127;
  auto noteOff = [&](int16_t c, int16_t m) {
    if (x.noteOn) { emit3(0x80 | x.noteCh, x.noteNum, 0); x.noteOn = false; }
    else if (c >= 0) emit3(0x80 | c, (uint8_t)m, 0);
  };
  switch (x.type) {
    case B_NOTE:
      if (pressed) { noteOff(-1, -1); emit3(0x90 | ch, n, vel); x.noteOn = true; x.noteCh = ch; x.noteNum = n; }
      else noteOff(ch, n);
      break;
    case B_CC_HOLD: if (pressed || x.offSend != 0) emit3(0xB0 | ch, n, (pressed ? x.val : x.off) & 127); break;
    case B_CC_TOGGLE: if (pressed) { x.tog = !x.tog; emit3(0xB0 | ch, n, (x.tog ? x.val : x.off) & 127); } break;
    case B_CC_STEPS:
      if (pressed) {
        uint8_t ns = x.nSteps ? x.nSteps : 2;
        x.stepIdx = (int8_t)((x.stepIdx + 1) % ns);
        uint8_t val = x.nSteps ? x.steps[x.stepIdx] : (x.stepIdx ? 127 : 0);
        emit3(0xB0 | ch, n, val & 127);
      }
      break;
    case B_PC: if (pressed) emit2(0xC0 | ch, n); break;
    case B_NOTE_TOGGLE:
      if (pressed) {
        x.tog = !x.tog;
        if (x.tog) { noteOff(-1, -1); emit3(0x90 | ch, n, vel); x.noteOn = true; x.noteCh = ch; x.noteNum = n; }
        else noteOff(ch, n);
      }
      break;
    case B_NOTE_SHORT:
      if (pressed) {
        if (x.shortOn) emit3(0x80 | x.shortCh, x.shortNum, 0);
        emit3(0x90 | ch, n, vel); x.shortOn = true; x.shortCh = ch; x.shortNum = n; x.shortOffAt = engineNow() + 100;
      }
      break;
  }
}

static void buttonEvent(uint8_t id, bool pressed) {
  EBlock& blk = ep.blocks[id];
  uint8_t ch = blk.bCh & 15, n = blk.bNum & 127;
  EBlock* ref = (blk.ref < ep.nBlocks && ep.blocks[blk.ref].axisMode) ? &ep.blocks[blk.ref] : nullptr;
  uint8_t vel = (blk.bVal ? blk.bVal : 1) & 127;
  switch (blk.bType) {
    case B_NOTE:
      if (pressed) { btnNoteOff(blk, -1, -1); emit3(0x90 | ch, n, vel); blk.btnNoteOn = true; blk.btnNoteCh = ch; blk.btnNoteNum = n; }
      else btnNoteOff(blk, ch, n);
      break;
    case B_CC_HOLD: if (pressed || blk.bOffSend != 0) emit3(0xB0 | ch, n, (pressed ? blk.bVal : blk.bOff) & 127); break;
    case B_CC_TOGGLE: if (pressed) { blk.tog = !blk.tog; emit3(0xB0 | ch, n, (blk.tog ? blk.bVal : blk.bOff) & 127); } break;
    case B_CC_STEPS:
      if (pressed) {
        uint8_t ns = blk.nSteps ? blk.nSteps : 2;
        blk.stepIdx = (int8_t)((blk.stepIdx + 1) % ns);
        uint8_t val = blk.nSteps ? blk.steps[blk.stepIdx] : (blk.stepIdx ? 127 : 0);
        emit3(0xB0 | ch, n, val & 127);
      }
      break;
    case B_PC: if (pressed) emit2(0xC0 | ch, n); break;
    case B_NOTE_TOGGLE:
      if (pressed) {
        blk.tog = !blk.tog;
        if (blk.tog) { btnNoteOff(blk, -1, -1); emit3(0x90 | ch, n, vel); blk.btnNoteOn = true; blk.btnNoteCh = ch; blk.btnNoteNum = n; }
        else btnNoteOff(blk, ch, n);
      }
      break;
    case B_NOTE_SHORT:
      if (pressed) {
        if (blk.shortOn) emit3(0x80 | blk.shortCh, blk.shortNum, 0);
        emit3(0x90 | ch, n, vel); blk.shortOn = true; blk.shortCh = ch; blk.shortNum = n; blk.shortOffAt = engineNow() + 100;
      }
      break;
    case B_INV_TOGGLE: if (pressed && ref) { ref->invFlip = !ref->invFlip; baseBlock(*ref, true); } break;
    case B_INV_HOLD: if (ref) { ref->invFlip = pressed; baseBlock(*ref, true); } break;
    case B_MUTE_TOGGLE: if (pressed && ref) { bool w = axisMuted(*ref); ref->muteLatch = !ref->muteLatch; muteChanged(blk.ref, w); } break;
    case B_MUTE_HOLD:
      if (ref) { bool w = axisMuted(*ref); if (pressed) ref->muteHeld++; else if (ref->muteHeld) ref->muteHeld--; muteChanged(blk.ref, w); }
      break;
    case B_GATE:
      if (ref) { if (pressed) ref->gateHeld++; else if (ref->gateHeld) ref->gateHeld--; baseBlock(*ref, true); }
      break;
    case B_LAYER_HOLD: {
      uint8_t l = n < 1 ? 1 : (n > E_LAYERS ? E_LAYERS : n);
      uint8_t w = 0; for (uint8_t i = 0; i < eHeldN; i++) if (eHeld[i] != l) eHeld[w++] = eHeld[i];
      eHeldN = w;
      if (pressed && eHeldN < 8) eHeld[eHeldN++] = l;
      updateLayer();
      break;
    }
    case B_LAYER_TOGGLE: {
      uint8_t l = n < 1 ? 1 : (n > E_LAYERS ? E_LAYERS : n);
      if (pressed) { eLatched = eLatched == l ? 0 : l; updateLayer(); }
      break;
    }
    case B_PRESET: if (pressed) enginePresetRequest((uint8_t)((n < 1 ? 1 : (n > NUM_PRESETS ? NUM_PRESETS : n)) - 1)); break;
    case B_SEND_ALL: if (pressed) eSendAllPending = true; break;
  }
  for (uint8_t k = 0; k < blk.nX && k < E_MAX_BX; k++) btnMidiX(blk.x[k], pressed);
}

static const uint8_t HOLD_TYPES[] = { B_NOTE, B_CC_HOLD, B_INV_HOLD, B_LAYER_HOLD, B_MUTE_HOLD, B_GATE };
static bool isHoldType(uint8_t t) { for (uint8_t x : HOLD_TYPES) if (x == t) return true; return false; }
static bool btnHasHold(const EBlock& b) {
  if (isHoldType(b.bType)) return true;
  for (uint8_t k = 0; k < b.nX && k < E_MAX_BX; k++) if (isHoldType(b.x[k].type)) return true;
  return false;
}

// Gehaltene Tasten loslassen, alle Noten beenden (vor Preset-Wechsel / Ausstecken)
void engineReleaseAll() {
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    if (!b.pressed) continue;
    b.pressed = false;
    if (!b.axisMode && btnHasHold(b)) buttonEvent(i, false);
  }
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    b.muteHeld = 0; b.gateHeld = 0;
    btnNoteOff(b, -1, -1);
    for (uint8_t k = 0; k < E_MAX_TGT; k++) if (b.nNoteOn[k]) { emit3(0x80 | b.nNoteCh[k], b.nNoteNum[k], 0); b.nNoteOn[k] = false; }
    if (b.shortOn) { emit3(0x80 | b.shortCh, b.shortNum, 0); b.shortOn = false; }
    for (uint8_t k = 0; k < b.nX && k < E_MAX_BX; k++) {
      EBtnX& x = b.x[k];
      if (x.noteOn) { emit3(0x80 | x.noteCh, x.noteNum, 0); x.noteOn = false; }
      if (x.shortOn) { emit3(0x80 | x.shortCh, x.shortNum, 0); x.shortOn = false; }
    }
  }
  swNotesOffAll();
}

// Gedrueckte Tasten gelten als schon verarbeitet (kein nachtraegliches Ausloesen)
static void syncPressed() {
  for (uint8_t i = 0; i < ep.nBlocks; i++) { EBlock& b = ep.blocks[i]; b.pressed = false; }
  for (uint8_t i = 0; i < ep.nBlocks; i++) { EBlock& b = ep.blocks[i]; b.pressed = !b.axisMode && isActive(b) ? srcPressed(b) : false; }
}

// Laufzeit-Zustaende eines frisch geladenen Presets zuruecksetzen
void engineResetRuntime() {
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    b.pressed = false; b.tog = false; b.stepIdx = -1; b.invFlip = false; b.muteLatch = false;
    b.muteHeld = 0; b.gateHeld = 0; b.btnNoteOn = false; b.shortOn = false;
    for (uint8_t k = 0; k < E_MAX_BX; k++) { EBtnX& x = b.x[k]; x.tog = false; x.stepIdx = -1; x.noteOn = false; x.shortOn = false; }
    for (uint8_t k = 0; k < E_MAX_TGT; k++) { b.lastValid[k] = false; b.swNoteOn[k] = false; b.nNoteOn[k] = false; }
  }
}

// Neues Preset aktiv machen (ep wurde vorher mit engineParse/engineDefault gefuellt)
void engineStart() {
  eHeldN = 0; eLatched = 0; eActiveLayer = 0; eSendAllPending = false;
  syncPressed();
  baseline();
}

// Eingaben haben sich geaendert (oder Joystick ein-/ausgesteckt)
// Rauschfilter je Achse (wie im Uebersetzer): Bewegung in dieselbe Richtung wird
// sofort uebernommen, eine Umkehr erst ab E_BACKLASH. Billige Potis zittern in Ruhe
// um einen Messschritt; ohne Filter wuerde dann staendig derselbe CC hin und her gesendet.
static int32_t axHold[16]; static int8_t axDir[16]; static bool axInit = false;
static void filterAxes(EInputs& x, bool reset) {
  for (uint8_t k = 0; k < 16; k++) {
    int32_t v = x.axis[k];
    if (v < 0 || reset || !axInit || axHold[k] < 0) { axHold[k] = v; axDir[k] = 0; continue; }
    int32_t h = axHold[k];
    if (v > h) { if (axDir[k] >= 0 || v - h > E_BACKLASH) { axHold[k] = v; axDir[k] = 1; } }
    else if (v < h) { if (axDir[k] <= 0 || h - v > E_BACKLASH) { axHold[k] = v; axDir[k] = -1; } }
    x.axis[k] = axHold[k];
  }
  axInit = true;
}
void engineInput(const EInputs& in, bool layoutChanged) {
  if (layoutChanged) { engineReleaseAll(); ein = in; filterAxes(ein, true); engineStart(); return; }
  ein = in; filterAxes(ein, false);
  // Tasten zuerst: eine gerade gedrueckte Ebenen-Taste gilt sofort fuer die Achsen
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    if (b.axisMode) continue;
    bool p = isActive(b) ? srcPressed(b) : false;
    if (b.pressed != p) { b.pressed = p; buttonEvent(i, p); }
  }
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    if (!b.axisMode || !isActive(b) || axisMuted(b) || axisGated(i)) continue;
    int32_t raw = srcRaw(b);
    if (raw < 0) continue;
    int32_t v = shapeAxis(raw, b);
    uint8_t n = tgtCount(b, eActiveLayer);
    for (uint8_t k = 0; k < n && k < E_MAX_TGT; k++) {
      ETarget& t = tgt(b, eActiveLayer, k);
      if (t.type == T_OFF) continue;
      if (isSwitchT(t)) {
        bool wasIn = b.lastValid[k] && b.last[k] == 1;
        int32_t st = swIn(v, t, wasIn) ? 1 : 0;
        if (!b.lastValid[k] || st != b.last[k]) { sendSwitch(b, k, t, st); b.last[k] = st; b.lastValid[k] = true; }
        continue;
      }
      double f = targetF(v, t);
      int32_t val = targetValue(t, f, v);
      if (b.lastValid[k] && val == b.last[k]) continue;
      bool ends = t.type == T_PB ? (val == (int32_t)jsRound(t.mn * 129.0) || val == (int32_t)jsRound(t.mx * 129.0)) : (val == t.mn || val == t.mx);
      // Hysterese gegen Flackern an Stufengrenzen
      bool far = !b.lastValid[k] || (t.type == T_PB ? labs(val - b.last[k]) > E_HYST_PB : fabs(f - b.last[k]) > E_HYST_STEP);
      if (far || ends) { b.last[k] = sendTarget(b, k, t, f); b.lastValid[k] = true; }
    }
  }
}

// Zeitgesteuertes: Noten-Enden, "Alle Werte senden"
void engineTick() {
  uint32_t now = engineNow();
  for (uint8_t i = 0; i < ep.nBlocks; i++) {
    EBlock& b = ep.blocks[i];
    for (uint8_t k = 0; k < E_MAX_TGT; k++)
      if (b.nNoteOn[k] && (int32_t)(now - b.nNoteOffAt[k]) >= 0) { emit3(0x80 | b.nNoteCh[k], b.nNoteNum[k], 0); b.nNoteOn[k] = false; }
    if (b.shortOn && (int32_t)(now - b.shortOffAt) >= 0) { emit3(0x80 | b.shortCh, b.shortNum, 0); b.shortOn = false; }
    for (uint8_t k = 0; k < b.nX && k < E_MAX_BX; k++) {
      EBtnX& x = b.x[k];
      if (x.shortOn && (int32_t)(now - x.shortOffAt) >= 0) { emit3(0x80 | x.shortCh, x.shortNum, 0); x.shortOn = false; }
    }
  }
  if (eSendAllPending) {
    eSendAllPending = false;
    for (uint8_t i = 0; i < ep.nBlocks; i++) if (ep.blocks[i].axisMode && !axisMuted(ep.blocks[i])) sendAxis(ep.blocks[i]);
    for (uint8_t i = 0; i < ep.nBlocks; i++) if (ep.blocks[i].axisMode) baseBlock(ep.blocks[i], false);
  }
}
uint8_t engineActiveLayer() { return eActiveLayer; }
// ======================= ENGINE END ===================================

// ======================= Core 1: USB-Host ============================

Adafruit_USBH_Host USBHost;
Layout layoutHost;          // nur Core 1
uint8_t activeAddr = 0, activeInst = 0;
bool activeValid = false;

// Joystick-Beschreibung auswerten und aktivieren. true = ist ein Joystick.
static bool activateJoystick(uint8_t dev_addr, uint8_t instance, const uint8_t* desc, uint16_t len) {
  Layout L;
  parseDescriptor(desc, len, L);
  mutex_enter_blocking(&joyMutex);
  diagShared.pAxes = L.numAxes; diagShared.pButtons = L.numButtons;
  diagShared.pHat = L.hasHat ? 1 : 0; diagShared.pRid = L.usesReportId ? 1 : 0;
  diagShared.verdict = (L.numAxes == 0 && L.numButtons == 0) ? 2 : 1;
  mutex_exit(&joyMutex);
  if (L.numAxes == 0 && L.numButtons == 0) return false;  // kein Joystick (z. B. Tastatur-Interface)

  layoutHost = L;
  activeAddr = dev_addr; activeInst = instance; activeValid = true;
  uint16_t vid = 0, pid = 0;
  tuh_vid_pid_get(dev_addr, &vid, &pid);

  mutex_enter_blocking(&joyMutex);
  layoutShared = L;
  stateShared.connected = true;
  stateShared.vid = vid; stateShared.pid = pid;
  for (uint8_t i = 0; i < MAX_AXES; i++) stateShared.axes[i] = 8192;
  stateShared.buttons = 0;
  stateShared.hat = -1;
  stateShared.layoutSeq++;
  stateShared.seq++;
  mutex_exit(&joyMutex);
  return true;
}

// Lange Beschreibungen (Force-Feedback-Joysticks) holt die Firmware selbst,
// weil TinyUSB nur Beschreibungen bis 256 Byte einliest.
static uint8_t bigDesc[4096];
static bool bigDescBusy = false;
// Anfrage wird in loop1 gestellt, sobald der Steuerkanal frei ist (nicht mitten in der Anmeldung)
static bool fetchPending = false;
static uint8_t fetchAddr = 0, fetchInst = 0, fetchItf = 0;
static uint16_t fetchTries = 0;

static void bigDescDone(tuh_xfer_t* xfer) {
  uint8_t addr = (uint8_t)((xfer->user_data >> 8) & 0xFF);
  uint8_t inst = (uint8_t)(xfer->user_data & 0xFF);
  bigDescBusy = false;
  mutex_enter_blocking(&joyMutex);
  diagShared.fetchResult = (uint8_t)xfer->result;
  diagShared.fetchLen = (uint16_t)xfer->actual_len;
  diagShared.fetchState = (xfer->result == XFER_RESULT_SUCCESS) ? 2 : 3;
  mutex_exit(&joyMutex);
  if (xfer->result == XFER_RESULT_SUCCESS && !activeValid) {
    activateJoystick(addr, inst, bigDesc, (uint16_t)xfer->actual_len);
  }
}

void setup1() {
#ifdef PIN_5V_EN
  pinMode(PIN_5V_EN, OUTPUT);
  digitalWrite(PIN_5V_EN, PIN_5V_EN_STATE);  // 5 V fuer den Joystick einschalten
#endif
  pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
  pio_cfg.pin_dp = PIN_USB_HOST_DP;
  USBHost.configure_pio_usb(1, &pio_cfg);
  USBHost.begin(1);
}

void loop1() {
  USBHost.task();
  // Lange Joystick-Beschreibung anfordern, sobald es geht
  if (fetchPending && !bigDescBusy) {
    if (!tuh_mounted(fetchAddr)) {
      fetchPending = false;
    } else if (tuh_descriptor_get_hid_report(fetchAddr, fetchItf, 0x22 /* Report */, 0,
                                             bigDesc, sizeof(bigDesc), bigDescDone,
                                             ((uintptr_t)fetchAddr << 8) | fetchInst)) {
      bigDescBusy = true; fetchPending = false;
    } else if (++fetchTries > 2000) {   // ca. 2 s lang immer wieder versucht
      fetchPending = false;
      mutex_enter_blocking(&joyMutex);
      diagShared.fetchState = 4;
      mutex_exit(&joyMutex);
    } else {
      delay(1);
    }
  }
  // Fuer die Diagnose: welche USB-Geraete sind angemeldet?
  static uint32_t nextScan = 0;
  if ((int32_t)(millis() - nextScan) >= 0) {
    nextScan = millis() + 500;
    uint8_t n = 0; uint16_t vid = 0, pid = 0;
    for (uint8_t a = 1; a <= CFG_TUH_DEVICE_MAX; a++) {
      if (tuh_mounted(a)) {
        if (n == 0) tuh_vid_pid_get(a, &vid, &pid);
        n++;
      }
    }
    mutex_enter_blocking(&joyMutex);
    diagShared.devCount = n; diagShared.devVid = vid; diagShared.devPid = pid;
    mutex_exit(&joyMutex);
  }
}

extern "C" {

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* desc_report, uint16_t desc_len) {
  mutex_enter_blocking(&joyMutex);
  if (diagShared.hidMounts < 255) diagShared.hidMounts++;
  diagShared.hidAddr = dev_addr; diagShared.hidInst = instance;
  diagShared.hidProto = tuh_hid_interface_protocol(dev_addr, instance);
  diagShared.descLen = desc_len;
  mutex_exit(&joyMutex);

  if (!activeValid) {
    if (desc_report != NULL && desc_len > 0) {
      activateJoystick(dev_addr, instance, desc_report, desc_len);
    } else if (!bigDescBusy && !fetchPending) {
      // Beschreibung war zu lang: gleich selbst anfordern (in loop1)
      uint8_t itf = instance;
      tuh_itf_info_t info;
      if (tuh_hid_itf_get_info(dev_addr, instance, &info)) itf = info.desc.bInterfaceNumber;
      fetchAddr = dev_addr; fetchInst = instance; fetchItf = itf; fetchTries = 0;
      fetchPending = true;
      mutex_enter_blocking(&joyMutex);
      diagShared.fetchState = 1;
      mutex_exit(&joyMutex);
    }
  }
  tuh_hid_receive_report(dev_addr, instance);  // Berichte immer empfangen (auch fuer die Diagnose)
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance) {
  if (fetchPending && dev_addr == fetchAddr) fetchPending = false;
  if (!activeValid || dev_addr != activeAddr || instance != activeInst) return;
  activeValid = false;
  mutex_enter_blocking(&joyMutex);
  memset(&layoutShared, 0, sizeof(layoutShared));
  stateShared.connected = false;
  stateShared.buttons = 0;
  stateShared.hat = -1;
  stateShared.layoutSeq++;
  stateShared.seq++;
  mutex_exit(&joyMutex);
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  mutex_enter_blocking(&joyMutex);
  diagShared.reports++;
  diagShared.lastLen = (uint8_t)(len > 255 ? 255 : len);
  for (uint8_t i = 0; i < 12; i++) diagShared.lastRep[i] = i < len ? report[i] : 0;
  mutex_exit(&joyMutex);
  if (activeValid && dev_addr == activeAddr && instance == activeInst && len > 0) {
    const Layout& L = layoutHost;
    uint8_t rid = 0;
    const uint8_t* data = report;
    uint16_t dlen = len;
    if (L.usesReportId) { rid = report[0]; data = report + 1; dlen = len - 1; }

    mutex_enter_blocking(&joyMutex);
    bool changed = false;
    for (uint8_t i = 0; i < L.numAxes; i++) {
      const Field& f = L.axes[i];
      if (f.reportId != rid) continue;
      int32_t raw = readField(data, dlen, f);
      int32_t span = f.lmax - f.lmin;
      int32_t v = span > 0 ? (int32_t)(((int64_t)(raw - f.lmin) * 16383) / span) : 0;
      if (v < 0) v = 0; if (v > 16383) v = 16383;
      if (stateShared.axes[i] != v) { stateShared.axes[i] = (uint16_t)v; changed = true; }
    }
    uint32_t btn = stateShared.buttons;
    for (uint8_t i = 0; i < L.numButtons; i++) {
      const Field& f = L.buttons[i];
      if (f.reportId != rid) continue;
      if (readField(data, dlen, f)) btn |= (1UL << i); else btn &= ~(1UL << i);
    }
    if (btn != stateShared.buttons) { stateShared.buttons = btn; changed = true; }
    if (L.hasHat && L.hat.reportId == rid) {
      int32_t raw = readField(data, dlen, L.hat);
      int8_t dir = -1;
      if (raw >= L.hat.lmin && raw <= L.hat.lmax) {
        dir = (int8_t)(raw - L.hat.lmin);
        if (L.hat.lmax - L.hat.lmin == 3) dir *= 2;  // 4-Wege-Hat
        if (dir > 7) dir = -1;
      }
      if (dir != stateShared.hat) { stateShared.hat = dir; changed = true; }
    }
    if (changed) stateShared.seq++;
    mutex_exit(&joyMutex);
  }
  tuh_hid_receive_report(dev_addr, instance);
}

}  // extern "C"


// ======================= Core 0: USB-MIDI ============================

struct MidiSettings : public midi::DefaultSettings {
  static const unsigned SysExMaxSize = 512;
  static const long BaudRate = 31250;  // verlangt ab MIDI Library 5.0.2, bei USB ohne Wirkung
};

Adafruit_USBD_MIDI usb_midi;
// Von Hand angelegt statt mit MIDI_CREATE_CUSTOM_INSTANCE: Der Kurzbefehl gibt
// die Einstellungen nur an den Anschluss weiter, der Empfang bliebe bei 128 Byte
// SysEx und wuerde die Datenbloecke des Uebersetzers (bis 217 Byte) zerschneiden.
midi::SerialMIDI<Adafruit_USBD_MIDI, MidiSettings> usbMidiTransport(usb_midi);
midi::MidiInterface<midi::SerialMIDI<Adafruit_USBD_MIDI, MidiSettings>, MidiSettings> MIDI(usbMidiTransport);
static_assert(decltype(MIDI)::Settings::SysExMaxSize >= 256, "SysEx-Puffer zu klein fuer die Preset-Uebertragung");

Layout layoutLocal;
JoyState stateLocal;
uint32_t lastSeq = 0xFFFFFFFF, lastLayoutSeq = 0xFFFFFFFF;
int8_t axisChromeIdx[MAX_AXES];   // Feather-Achse -> Chrome-Achsnummer

// Globale Einstellungen
struct GlobalCfg { uint8_t pcEnabled, pcChannel, startPreset; };   // pcChannel 16 = alle
GlobalCfg gcfg = { 1, 16, 0 };
bool fsOk = false;
uint8_t activePreset = 0;
uint8_t storedMask[NUM_PRESETS / 8];   // welche Preset-Plaetze im Speicher liegen (1 Bit je Platz)
bool isStored(uint8_t s) { return storedMask[s >> 3] & (1 << (s & 7)); }
void setStored(uint8_t s, bool on) { if (on) storedMask[s >> 3] |= (1 << (s & 7)); else storedMask[s >> 3] &= ~(1 << (s & 7)); }
int16_t pendingPreset = -1;

// ---------- Senden aus der Engine ----------
void engineEmit(uint8_t st, uint8_t d1, uint8_t d2, uint8_t len) {
  uint8_t ch = (st & 0x0F) + 1;
  switch (st & 0xF0) {
    case 0x80: MIDI.sendNoteOff(d1, 0, ch); break;
    case 0x90: MIDI.sendNoteOn(d1, d2, ch); break;
    case 0xB0: MIDI.sendControlChange(d1, d2, ch); break;
    case 0xC0: MIDI.sendProgramChange(d1, ch); break;
    case 0xD0: MIDI.sendAfterTouch(d1, ch); break;
    case 0xE0: MIDI.sendPitchBend((int)(((uint16_t)d2 << 7) | d1) - 8192, ch); break;
  }
  (void)len;
}
uint32_t engineNow() { return millis(); }
void enginePresetRequest(uint8_t slot) { pendingPreset = slot; }

// ---------- LED ----------
// Zahl blinken: lange Blinker = Zehner, kurze = Einer
uint8_t blinkLong = 0, blinkShort = 0;
bool blinkWasLong = false;
uint32_t blinkNext = 0;
bool blinkOn = false;
void startBlink(uint8_t count) { blinkLong = count / 10; blinkShort = count % 10; blinkOn = false; blinkNext = millis(); digitalWrite(LED_BUILTIN, LOW); }
void updateBlink() {
  if (blinkLong == 0 && blinkShort == 0 && !blinkOn) return;
  if ((int32_t)(millis() - blinkNext) < 0) return;
  if (blinkOn) {
    digitalWrite(LED_BUILTIN, LOW); blinkOn = false;
    // nach dem letzten langen Blinker eine laengere Pause vor den Einern
    blinkNext = millis() + (blinkLong == 0 && blinkShort > 0 && blinkWasLong ? 600 : 220);
  } else if (blinkLong > 0) {
    digitalWrite(LED_BUILTIN, HIGH); blinkOn = true; blinkLong--; blinkWasLong = true;
    blinkNext = millis() + 450;
  } else if (blinkShort > 0) {
    digitalWrite(LED_BUILTIN, HIGH); blinkOn = true; blinkShort--; blinkWasLong = false;
    blinkNext = millis() + 120;
  }
}

// ---------- Eingaben fuer die Engine (Chrome-Nummerierung) ----------
void buildAxisMap() {
  for (uint8_t i = 0; i < MAX_AXES; i++) axisChromeIdx[i] = -1;
  bool used[16] = { false };
  // Standard-Achsen: X=0, Y=1, Z=2, Rx=3, Ry=4, Rz=5, Slider=6, Dial=7, Wheel=8 (wie Chrome unter Windows)
  for (uint8_t i = 0; i < layoutLocal.numAxes; i++) {
    uint8_t k = layoutLocal.axes[i].kind;
    if (k <= 8 && !used[k]) { axisChromeIdx[i] = k; used[k] = true; }
  }
  used[9] = layoutLocal.hasHat;   // Chrome legt den Hat auf Achse 9
  // andere Achsen (z. B. Ruder, Schubregler aus dem Simulations-Bereich) auf freie Plaetze
  for (uint8_t i = 0; i < layoutLocal.numAxes; i++) {
    if (axisChromeIdx[i] >= 0) continue;
    for (uint8_t k = 0; k < 16; k++) if (!used[k]) { axisChromeIdx[i] = k; used[k] = true; break; }
  }
}

EInputs makeInputs() {
  EInputs in;
  memset(&in, 0, sizeof(in));
  in.connected = stateLocal.connected;
  for (uint8_t k = 0; k < 16; k++) in.axis[k] = -1;
  if (!in.connected) { in.hat = -1; return in; }
  for (uint8_t i = 0; i < layoutLocal.numAxes; i++)
    if (axisChromeIdx[i] >= 0) in.axis[axisChromeIdx[i]] = stateLocal.axes[i];
  for (uint8_t i = 0; i < layoutLocal.numButtons; i++) {
    uint8_t c = layoutLocal.buttons[i].kind;
    if (c >= 32) continue;
    in.buttonsPresent |= (1UL << c);
    if ((stateLocal.buttons >> i) & 1) in.buttons |= (1UL << c);
  }
  in.hasHat = layoutLocal.hasHat;
  in.hat = stateLocal.hat;
  return in;
}

// ---------- Speicher (LittleFS) ----------
static uint8_t blobBuf[E_BLOB_MAX];
static EPreset epCheck;           // zum Pruefen neuer Daten, bevor sie gespeichert werden

void presetPath(uint8_t slot, char* p) { snprintf(p, 16, "/p%u.bin", slot); }

void scanStored() {
  memset(storedMask, 0, sizeof(storedMask));
  if (!fsOk) return;
  char p[16];
  for (uint16_t i = 0; i < NUM_PRESETS; i++) { presetPath((uint8_t)i, p); if (LittleFS.exists(p)) setStored((uint8_t)i, true); }
}

void loadGlobal() {
  if (!fsOk) return;
  File f = LittleFS.open("/global.bin", "r");
  if (!f) return;
  uint8_t d[3];
  if (f.read(d, 3) == 3) { gcfg.pcEnabled = d[0] ? 1 : 0; gcfg.pcChannel = d[1] > 16 ? 16 : d[1]; gcfg.startPreset = d[2] & 127; }
  f.close();
}
bool saveGlobal() {
  if (!fsOk) return false;
  File f = LittleFS.open("/global.bin", "w");
  if (!f) return false;
  uint8_t d[3] = { gcfg.pcEnabled, gcfg.pcChannel, gcfg.startPreset };
  bool ok = f.write(d, 3) == 3;
  f.close();
  return ok;
}

// Preset aus dem Speicher laden (oder Werkseinstellung) und aktiv machen
void selectPreset(uint8_t slot, bool notify);
void loadPresetInto(uint8_t slot) {
  bool ok = false;
  if (fsOk) {
    char p[16]; presetPath(slot, p);
    File f = LittleFS.open(p, "r");
    if (f) {
      size_t n = f.size();
      if (n > 0 && n <= sizeof(blobBuf) && f.read(blobBuf, n) == n) ok = engineParse(blobBuf, (uint16_t)n, ep);
      f.close();
    }
  }
  if (!ok) engineDefault(ep, slot, makeInputs());
}

// ---------- SysEx-Protokoll ----------
// F0 7D 4A 4D <cmd> <daten...> F7   (7D = nicht-kommerziell)
const uint8_t SX_ID0 = 0x7D, SX_ID1 = 0x4A, SX_ID2 = 0x4D;
enum : uint8_t {
  CMD_GET_INFO = 0x01, CMD_GET_DIAG = 0x0B,
  CMD_BEGIN = 0x20, CMD_DATA = 0x21, CMD_END = 0x22, CMD_SET_GLOBAL = 0x23, CMD_SELECT = 0x24, CMD_CLEAR = 0x25,
  CMD_LIVE = 0x26,
  RSP_INFO = 0x11, RSP_ACTIVE = 0x17, RSP_LIVE = 0x18, RSP_DIAG = 0x1B, RSP_ACK = 0x30
};
enum : uint8_t { ST_OK = 0, ST_LEN = 1, ST_SUM = 2, ST_PARSE = 3, ST_FS = 4, ST_SEQ = 5, ST_FULL = 6 };

void sendSx(uint8_t cmd, const uint8_t* data, uint16_t len) {
  static uint8_t buf[200];
  if ((uint32_t)len + 4 > sizeof(buf)) return;
  buf[0] = SX_ID0; buf[1] = SX_ID1; buf[2] = SX_ID2; buf[3] = cmd;
  memcpy(buf + 4, data, len);
  MIDI.sendSysEx(len + 4, buf, false);
}
static uint16_t put21(uint8_t* d, uint16_t n, uint32_t v) {
  d[n++] = (v >> 14) & 0x7F; d[n++] = (v >> 7) & 0x7F; d[n++] = v & 0x7F; return n;
}
static uint32_t get21(const uint8_t* p) { return ((uint32_t)(p[0] & 0x7F) << 14) | ((uint32_t)(p[1] & 0x7F) << 7) | (p[2] & 0x7F); }
void sendAck(uint8_t cmd, uint8_t status, uint32_t detail) {
  uint8_t d[8]; uint16_t n = 0;
  d[n++] = cmd & 0x7F; d[n++] = status & 0x7F; n = put21(d, n, detail);
  sendSx(RSP_ACK, d, n);
}

void sendInfo() {
  uint8_t d[64]; uint16_t n = 0;
  d[n++] = FW_VERSION;
  d[n++] = stateLocal.connected ? 1 : 0;
  n = put21(d, n, stateLocal.vid); n = put21(d, n, stateLocal.pid);
  d[n++] = fsOk ? 1 : 0;
  d[n++] = activePreset;
  d[n++] = layoutLocal.numAxes;
  for (uint8_t i = 0; i < layoutLocal.numAxes; i++) d[n++] = (uint8_t)(axisChromeIdx[i] < 0 ? 127 : axisChromeIdx[i]);
  d[n++] = layoutLocal.numButtons;
  d[n++] = layoutLocal.hasHat ? 1 : 0;
  // belegte Plaetze: 128 Bit, je 7 Bit pro Byte (19 Bytes)
  for (uint8_t g = 0; g < (NUM_PRESETS + 6) / 7; g++) {
    uint8_t v = 0;
    for (uint8_t k = 0; k < 7; k++) { uint16_t s = g * 7 + k; if (s < NUM_PRESETS && isStored((uint8_t)s)) v |= 1 << k; }
    d[n++] = v;
  }
  d[n++] = gcfg.pcEnabled; d[n++] = gcfg.pcChannel; d[n++] = gcfg.startPreset;
  d[n++] = engineActiveLayer();
  sendSx(RSP_INFO, d, n);
}

void sendDiag() {
  Diag g;
  mutex_enter_blocking(&joyMutex);
  g = diagShared;
  mutex_exit(&joyMutex);
  uint8_t d[96]; uint16_t n = 0;
  n = put21(d, n, g.devCount); n = put21(d, n, g.devVid); n = put21(d, n, g.devPid);
  n = put21(d, n, g.hidMounts); n = put21(d, n, g.hidAddr); n = put21(d, n, g.hidInst); n = put21(d, n, g.hidProto);
  n = put21(d, n, g.descLen); n = put21(d, n, g.fetchState); n = put21(d, n, g.fetchLen); n = put21(d, n, g.fetchResult);
  n = put21(d, n, g.pAxes); n = put21(d, n, g.pButtons); n = put21(d, n, g.pHat); n = put21(d, n, g.pRid);
  n = put21(d, n, g.verdict); n = put21(d, n, g.reports & 0x1FFFFF); n = put21(d, n, g.lastLen);
  for (uint8_t i = 0; i < 12; i++) { d[n++] = g.lastRep[i] >> 4; d[n++] = g.lastRep[i] & 0x0F; }
  sendSx(RSP_DIAG, d, n);
}

// Live-Anzeige: Joystick-Werte an den Uebersetzer melden, solange er danach fragt
// (CMD_LIVE 1 alle ~1,5 s; ohne Nachfrage hoert der Feather nach 4 s von selbst auf).
// Format: [10 Achsen je 2x7 Bit, 127 127 = fehlt][Tasten da 5x7 Bit][Tasten gedrueckt 5x7 Bit][Hat 0..7, 127 = keiner/Mitte][Hat vorhanden]
uint32_t liveUntil = 0, liveLast = 0;
static uint16_t put32(uint8_t* d, uint16_t n, uint32_t v) { for (uint8_t k = 0; k < 5; k++) d[n++] = (v >> (7 * k)) & 0x7F; return n; }
void sendLive() {
  EInputs in = makeInputs();
  uint8_t d[40]; uint16_t n = 0;
  for (uint8_t k = 0; k < 10; k++) {
    if (in.axis[k] < 0) { d[n++] = 127; d[n++] = 127; }
    else { d[n++] = (in.axis[k] >> 7) & 0x7F; d[n++] = in.axis[k] & 0x7F; }
  }
  n = put32(d, n, in.buttonsPresent); n = put32(d, n, in.buttons);
  d[n++] = in.hat < 0 ? 127 : (uint8_t)in.hat;
  d[n++] = in.hasHat ? 1 : 0;
  sendSx(RSP_LIVE, d, n);
  liveLast = millis();
}
void liveTick(bool changed) {
  if ((int32_t)(millis() - liveUntil) >= 0) return;
  uint32_t since = millis() - liveLast;
  if ((changed && since >= 30) || since >= 500) sendLive();
}

void sendActive() { uint8_t d[2] = { activePreset, engineActiveLayer() }; sendSx(RSP_ACTIVE, d, 2); }

void selectPreset(uint8_t slot, bool notify) {
  if (slot >= NUM_PRESETS) slot = NUM_PRESETS - 1;
  engineReleaseAll();
  activePreset = slot;
  loadPresetInto(slot);
  engineResetRuntime();
  engineStart();
  startBlink(slot + 1);
  if (notify) sendActive();
}

// Empfang eines Presets: BEGIN -> DATA ... -> END
static int16_t rxSlot = -1;
static uint16_t rxLen = 0, rxGot = 0;

void onSysEx(byte* data, unsigned size) {
  // data enthaelt F0 ... F7
  if (size < 6 || data[0] != 0xF0 || data[1] != SX_ID0 || data[2] != SX_ID1 || data[3] != SX_ID2) return;
  uint8_t cmd = data[4];
  const uint8_t* p = data + 5;
  uint16_t plen = size - 6;  // ohne Kopf und F7

  switch (cmd) {
    case CMD_GET_INFO: sendInfo(); break;
    case CMD_GET_DIAG: sendDiag(); break;
    case CMD_LIVE:
      liveUntil = (plen >= 1 && p[0]) ? millis() + 4000 : millis();
      if (plen >= 1 && p[0]) sendLive();
      break;
    case CMD_BEGIN: {
      if (plen < 4) { sendAck(cmd, ST_LEN, 0); break; }
      uint32_t len = get21(p + 1);
      if (len == 0 || len > sizeof(blobBuf) || (p[0] & 0x7F) >= NUM_PRESETS) { rxSlot = -1; sendAck(cmd, ST_LEN, len); break; }
      rxSlot = p[0] & 0x7F; rxLen = (uint16_t)len; rxGot = 0;
      sendAck(cmd, ST_OK, 0);
      break;
    }
    case CMD_DATA: {
      // [Offset 3x7 Bit][Daten: je 8 Bytes = 1 Byte mit den obersten Bits + 7 Bytes]
      if (rxSlot < 0 || plen < 3) { sendAck(cmd, ST_SEQ, 0); break; }
      uint32_t off = get21(p);
      if (off != rxGot) { sendAck(cmd, ST_SEQ, rxGot); break; }
      const uint8_t* q = p + 3; uint16_t ql = plen - 3;
      for (uint16_t g = 0; g < ql; g += 8) {
        uint8_t hi = q[g];
        for (uint8_t k = 1; k < 8 && g + k < ql; k++) {
          if (rxGot >= rxLen) break;
          blobBuf[rxGot++] = (uint8_t)(q[g + k] | (((hi >> (k - 1)) & 1) << 7));
        }
      }
      sendAck(cmd, ST_OK, rxGot);
      break;
    }
    case CMD_END: {
      if (rxSlot < 0 || plen < 3) { sendAck(cmd, ST_SEQ, 0); break; }
      if (rxGot != rxLen) { sendAck(cmd, ST_LEN, rxGot); rxSlot = -1; break; }
      uint32_t sum = 0;
      for (uint16_t i = 0; i < rxLen; i++) sum = (sum + blobBuf[i]) & 0x1FFFFF;
      if (sum != get21(p)) { sendAck(cmd, ST_SUM, sum); rxSlot = -1; break; }
      if (!engineParse(blobBuf, rxLen, epCheck)) { sendAck(cmd, ST_PARSE, 0); rxSlot = -1; break; }
      if (!fsOk) { sendAck(cmd, ST_FS, 0); rxSlot = -1; break; }
      char path[16]; presetPath((uint8_t)rxSlot, path);
      File f = LittleFS.open(path, "w");
      bool ok = f && f.write(blobBuf, rxLen) == rxLen;
      if (f) f.close();
      if (!ok) {
        // meist ist der Speicher voll: halbe Datei entfernen, Platz gilt als leer
        LittleFS.remove(path); setStored((uint8_t)rxSlot, false);
        sendAck(cmd, ST_FULL, 0); rxSlot = -1; break;
      }
      setStored((uint8_t)rxSlot, true);
      sendAck(cmd, ST_OK, rxLen);
      if (rxSlot == activePreset) selectPreset(activePreset, true);   // geaendertes aktives Preset sofort nutzen
      rxSlot = -1;
      break;
    }
    case CMD_SET_GLOBAL: {
      if (plen < 3) { sendAck(cmd, ST_LEN, 0); break; }
      gcfg.pcEnabled = p[0] ? 1 : 0; gcfg.pcChannel = p[1] > 16 ? 16 : p[1]; gcfg.startPreset = p[2] & 127;
      sendAck(cmd, saveGlobal() ? ST_OK : ST_FS, 0);
      break;
    }
    case CMD_SELECT:
      if (plen >= 1) selectPreset(p[0] & 0x7F, true);
      break;
    case CMD_CLEAR: {
      // Platz leeren: der Feather nutzt dort wieder seine Werkseinstellung
      if (plen < 1) { sendAck(cmd, ST_LEN, 0); break; }
      uint8_t slot = p[0] & 0x7F;
      if (slot >= NUM_PRESETS) { sendAck(cmd, ST_LEN, 0); break; }
      char path[16]; presetPath(slot, path);
      if (fsOk && LittleFS.exists(path)) LittleFS.remove(path);
      setStored(slot, false);
      sendAck(cmd, fsOk ? ST_OK : ST_FS, 0);
      if (slot == activePreset) selectPreset(activePreset, true);
      break;
    }
  }
}

void onProgramChange(byte channel, byte number) {
  if (!gcfg.pcEnabled) return;
  if (gcfg.pcChannel < 16 && channel != gcfg.pcChannel + 1) return;
  if (number < NUM_PRESETS) pendingPreset = number;
}

// Klappt die Anmeldung nicht (z. B. weil das angeschlossene Geraet beim Einschalten noch startet),
// meldet sich der Feather erneut an: nach 4 s, dann 8 s, dann alle 16 s.
uint32_t usbRetryAt = 0, usbRetryGap = 4000;
void usbWatch() {
  if (TinyUSBDevice.mounted()) { usbRetryGap = 4000; usbRetryAt = millis() + usbRetryGap; return; }
  if ((int32_t)(millis() - usbRetryAt) < 0) return;
  TinyUSBDevice.detach();
  delay(20);
  TinyUSBDevice.attach();
  if (usbRetryGap < 16000) usbRetryGap *= 2;
  usbRetryAt = millis() + usbRetryGap;
}

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

#if MIDI_ONLY_USB
  TinyUSBDevice.clearConfiguration();  // serielle Schnittstelle entfernen
#endif
  TinyUSBDevice.setManufacturerDescriptor("DIY");
  TinyUSBDevice.setProductDescriptor("Joystick MIDI");
  usb_midi.setStringDescriptor("Joystick MIDI");

  MIDI.begin(MIDI_CHANNEL_OMNI);
  MIDI.turnThruOff();
  MIDI.setHandleSystemExclusive(onSysEx);
  MIDI.setHandleProgramChange(onProgramChange);

  // Erst abmelden und alles vorbereiten, dann anmelden: Waehrend des Starts
  // (Speicher, 128 Plaetze, Preset laden) koennte der Feather USB-Anfragen nicht
  // rechtzeitig beantworten. Windows fragt mehrfach nach, manche Geraete geben auf.
  TinyUSBDevice.detach();

  fsOk = LittleFS.begin();
  loadGlobal();
  scanStored();
  buildAxisMap();
  selectPreset(gcfg.startPreset, false);

  delay(20);
  TinyUSBDevice.attach();
  usbRetryAt = millis() + 4000;
}


void loop() {
#ifdef TINYUSB_NEED_POLLING_TASK
  TinyUSBDevice.task();
#endif

  usbWatch();
  while (MIDI.read()) {}

  // Aktuellen Joystick-Zustand von Core 1 holen
  bool layoutChanged = false, stateChanged = false;
  mutex_enter_blocking(&joyMutex);
  if (stateShared.layoutSeq != lastLayoutSeq) {
    layoutLocal = layoutShared;
    lastLayoutSeq = stateShared.layoutSeq;
    layoutChanged = true;
  }
  if (stateShared.seq != lastSeq) {
    stateLocal = stateShared;
    lastSeq = stateShared.seq;
    stateChanged = true;
  }
  mutex_exit(&joyMutex);

  if (layoutChanged) {
    buildAxisMap();
    // Werkseinstellung haengt von den vorhandenen Achsen ab: Preset neu laden
    engineReleaseAll();
    loadPresetInto(activePreset);
    engineResetRuntime();
    engineInput(makeInputs(), true);
  } else if (stateChanged) {
    uint8_t before = engineActiveLayer();
    engineInput(makeInputs(), false);
    if (engineActiveLayer() != before) sendActive();
  }

  liveTick(stateChanged || layoutChanged);
  engineTick();
  if (pendingPreset >= 0) { uint8_t s = (uint8_t)pendingPreset; pendingPreset = -1; selectPreset(s, true); }
  updateBlink();
}
