// CoreS3 + Base LAN PoE v1.2 (W5500) + AT42QT1011 touch sensor on Port A.
//
// Touch: AT42QT1011 powered from GPIO2 (Port A), OUT read on GPIO1. Every
// accepted touch change is sent as an OSC /crt/<NODE_ID>/touch ,i message
// (0/1) over UDP to UDP_HOST_IP:UDP_HOST_PORT, repeated every OSC_REPEAT_MS.
// Sends are decoupled from touch polling and back off when the host is
// unreachable, so a dead host can't stall the loop.
// Touch changes are debounced (TOUCH_ON/OFF_DEBOUNCE_MS); an optional
// release hold then keeps a touch reported ON for releaseHoldMs more after
// the pad lets go (default 0); adjustable with on-screen - / + buttons or the
// UDP "rel <ms>" command, and persisted in flash.
// The LCD shows touch state, hold time, link/IP and the last received packet;
// an on-screen RECAL button (or UDP text "recal" on UDP_LISTEN_PORT)
// power-cycles the sensor so it recalibrates.
//
// Build variant: with -DTOUCH_CAP1203 (envs node1_cap..node4_cap) the
// AT42QT1011 is replaced by a SparkFun Qwiic CAP1203 slider on the same
// Port A pins, driven over I2C via M5.Ex_I2C (see TOUCH_CAP1203 blocks).
//
// The LCD and the W5500 share the SPI bus, so ALL display drawing and ALL
// Ethernet calls happen sequentially in the main loop (no tasks/threads) and
// no display startWrite() is ever held open across an Ethernet call.
//
// If the W5500 is missing (e.g. flashed on USB-only power without the base),
// touch + UI + RECAL still work; only network calls are skipped.

#include <M5Unified.h>
#include <SPI.h>
#include <M5_Ethernet.h>
#include <utility/w5100.h>  // W5100 raw register access, SPI_ETHERNET_SETTINGS
#include <driver/gpio.h>  // gpio_set_drive_capability, GPIO_NUM_x, GPIO_DRIVE_CAP_x
#include <ctype.h>        // tolower for the "recal" command compare
#include <Preferences.h>  // release-hold persistence (namespace "touch")
#include "osc_control.h"

// ------------------------------- pin map -----------------------------------
// Base LAN PoE v1.2 W5500 wiring on the CoreS3 M-Bus.
static constexpr int PIN_ETH_SCK  = 36;
static constexpr int PIN_ETH_MISO = 35;
static constexpr int PIN_ETH_MOSI = 37;
static constexpr int PIN_ETH_CS   = 9;
static constexpr int PIN_ETH_RST  = 7;
static constexpr int PIN_ETH_INT  = 14;  // defined for reference, unused

#if defined(TOUCH_CAP1203)
// SparkFun Qwiic CAP1203 (SEN-15344) on Port A, used as a real I2C bus.
// Wiring follows the standard Port A labels: SDA=GPIO2, SCL=GPIO1. Board VCC
// is fed 3.3 V externally (the Qwiic board's own pull-ups go to its VCC);
// never 5 V.
static constexpr int      PIN_CAP_SDA      = 2;
static constexpr int      PIN_CAP_SCL      = 1;
static constexpr uint8_t  CAP1203_ADDR     = 0x28;
static constexpr uint32_t CAP_I2C_FREQ     = 100000;
static constexpr uint8_t  CAP_PAD_MASK     = 0x04;   // only CS3 is wired/used
static constexpr unsigned long CAP_POLL_MS  = 5;     // CS3 delta poll
// Software hysteresis on the CS3 delta: ON at delta >= capThr, OFF only once
// delta falls below capThr minus CAP_HYST_PCT percent (see capThrOff).
static constexpr int      CAP_HYST_PCT     = 25;
// While ON, a delta of exactly 0 with the CS3 NOISE_FLAG bit set is a sample
// the chip's analog noise filter discarded, not a release: keep the state.
// The flag shows up 5-20 ms after the zero, so a zero is always held for
// CAP_NOISE_GRACE_MS first, then for as long as the flag was seen within
// CAP_NOISE_FLAG_MS (longer than one 35 ms sensing cycle). Capped at
// CAP_NOISE_HOLD_MAX_MS so a stuck flag can never hold a touch ON forever.
static constexpr unsigned long CAP_NOISE_GRACE_MS    = 40;
static constexpr unsigned long CAP_NOISE_FLAG_MS     = 50;
static constexpr unsigned long CAP_NOISE_HOLD_MAX_MS = 500;
static constexpr unsigned long CAP_RETRY_MS = 2000;  // re-init interval when lost
static constexpr unsigned long CAP_CFG_CHECK_MS = 1000; // chip-reset detector
// Stuck-ON guard. The chip's continuous automatic recalibration is
// suspended while a touch is reported, so if environmental drift pushes
// the delta over the threshold and it never clears, nothing resets it.
// A touch held longer than this forces a CS3 recalibration. If it was a
// real held hand, delta falls to ~0 (reports OFF) and on release the
// chip's negative-delta recalibration (~16 samples, ~0.6 s) re-baselines
// automatically. Set above the longest expected hold (currently ~1 min).
static constexpr unsigned long CAP_STUCK_MS = 60000;
// CAP1203 sensitivity, user-facing n in 1..32 (1x steps). Higher = more
// sensitive. 32 is the default (= the old fixed hw 32x / threshold 64);
// see capSensMap for how the steps are emulated.
static constexpr int      CAP_SENS_DEFAULT_X = 32;

// Registers (CAP1203 datasheet):
static constexpr uint8_t CAP_REG_MAIN_CONTROL  = 0x00;  // bit0 = INT
static constexpr uint8_t CAP_REG_GEN_STATUS    = 0x02;  // debug trace only
static constexpr uint8_t CAP_REG_INPUT_STATUS  = 0x03;  // bits0..2 = CS1..CS3
static constexpr uint8_t CAP_REG_NOISE_FLAG    = 0x0A;  // noise-hold + debug trace
static constexpr uint8_t CAP_REG_DELTA1        = 0x10;  // 0x10..0x12 = CS1..CS3
static constexpr uint8_t CAP_REG_SENSITIVITY   = 0x1F;
static constexpr uint8_t CAP_REG_CONFIG        = 0x20;  // bit3 = MAX_DUR_EN
static constexpr uint8_t CAP_REG_INPUT_ENABLE  = 0x21;
static constexpr uint8_t CAP_REG_CALIBRATE     = 0x26;
static constexpr uint8_t CAP_REG_MULT_TOUCH    = 0x2A;  // bit7 = MULT_BLK_EN
static constexpr uint8_t CAP_REG_THRESH1       = 0x30;  // 0x30..0x32 = CS1..CS3
static constexpr uint8_t CAP_REG_AVG_SAMP      = 0x24;  // debug trace only
static constexpr uint8_t CAP_REG_NOISE_THRESH  = 0x38;  // debug trace only
static constexpr uint8_t CAP_REG_CONFIG2       = 0x44;  // debug trace only
static constexpr uint8_t CAP_REG_PROD_ID       = 0xFD;  // expect 0x6D
static constexpr uint8_t CAP_REG_MFR_ID        = 0xFE;  // expect 0x5D
static constexpr uint8_t CAP_REG_REVISION      = 0xFF;
#else
// AT42QT1011 on Port A (red Grove). Port A's GPIO1/GPIO2 are normally the
// Ex_I2C bus; here they are repurposed as plain GPIO.
static constexpr int PIN_TOUCH_PWR = 2;  // -> sensor VDD. OUTPUT only, HIGH.
static constexpr int PIN_TOUCH_OUT = 1;  // <- sensor OUT. INPUT only, plain.
#endif

// ------------------------------ power config --------------------------------
// true  = board is powered by PoE through the base: the CoreS3 must NOT drive
//         5V onto the M-Bus (the base supplies it), so 5V bus output is off.
// false = USB-only power: the CoreS3 feeds 5V to the base over the M-Bus.
static constexpr bool POWER_FROM_POE = true;

// ------------------------------ node identity -------------------------------
// NODE_ID selects this board's podium: it is used in the OSC address
// /crt/<id>/touch and also derives the MAC and static IP last byte.
#ifndef NODE_ID
#define NODE_ID 1  // override per board: build_flags -DNODE_ID=n in platformio.ini
#endif
static_assert(NODE_ID >= 1 && NODE_ID <= 6, "NODE_ID must be 1..6");

// ------------------------------ network config ------------------------------
// Locally-administered MAC (02:... = LAA bit set). Ethernet.begin() takes a
// non-const uint8_t*, so this must not be const.
static uint8_t ETH_MAC[] = {0x02, 0x00, 0xC3, 0x53, 0x00, (uint8_t)NODE_ID};

// Host = the Mac's wired adapter (en5) on the direct switch link.
static const IPAddress UDP_HOST_IP(192, 168, 50, 2);
static constexpr uint16_t UDP_HOST_PORT   = 9000;   // OSC out
static constexpr uint16_t UDP_LISTEN_PORT = 9001;   // commands in

// Static fallback if DHCP fails (no DHCP server on the Mac<->switch<->board link).
// Per-board last byte .201-.204 comes from NODE_ID.
static const IPAddress STATIC_IP(192, 168, 50, 200 + NODE_ID);
static const IPAddress STATIC_GATEWAY(192, 168, 50, 1);
static const IPAddress STATIC_DNS(192, 168, 50, 1);
static const IPAddress STATIC_SUBNET(255, 255, 255, 0);

static constexpr unsigned long DHCP_TIMEOUT_MS          = 10000;
static constexpr unsigned long DHCP_RESPONSE_TIMEOUT_MS = 4000;

// ------------------------------- timing -------------------------------------
// Stable-raw windows. 40 ms spans more than one 35 ms CAP1203 sensing cycle,
// so a change must be confirmed by a second conversion before it is accepted.
static constexpr unsigned long TOUCH_ON_DEBOUNCE_MS  = 40;
static constexpr unsigned long TOUCH_OFF_DEBOUNCE_MS = 40;
#if !defined(TOUCH_CAP1203)
static constexpr unsigned long TOUCH_POWERUP_MS  = 500;   // sensor cal time after VDD on
static constexpr unsigned long TOUCH_RECAL_OFF_MS = 200;  // VDD low pulse for recal
#endif
static constexpr unsigned long OSC_REPEAT_MS     = 1000;  // OSC state repeat
static constexpr unsigned long OSC_REPEAT_FAIL_MS = 5000; // repeat while TX fails
static constexpr uint16_t ETH_RETRANS_TIMEOUT_MS = 50;    // W5500 RTR (ms)
static constexpr uint8_t  ETH_RETRANS_COUNT      = 2;     // W5500 RCR (retries)
static_assert(ETH_RETRANS_TIMEOUT_MS <= 6553, "RTR is 16-bit in 100 us units");
static constexpr unsigned long UI_REFRESH_MS     = 100;   // screen refresh >=10 Hz
static constexpr unsigned long STATUS_INTERVAL_MS = 2000; // serial status line
static constexpr unsigned long ERROR_PRINT_MS     = 2000; // W5500-missing serial msg
static constexpr unsigned long LINK_CACHE_MS      = 500;  // linkStatus poll limit
static constexpr unsigned long LOOP_SLOW_US       = 20000; // count loops slower than this

// Release hold: extra time a touch stays ON after the OFF debounce. Runtime-
// adjustable (screen - / + buttons, UDP "rel <ms>"), persisted in flash.
static constexpr unsigned long RELEASE_HOLD_DEFAULT_MS = 0;
static constexpr unsigned long RELEASE_HOLD_MAX_MS     = 5000;
static constexpr unsigned long RELEASE_HOLD_STEP_MS    = 250;

// ------------------------------- UI geometry --------------------------------
static constexpr int RECAL_BTN_X = 202, RECAL_BTN_Y = 188;
static constexpr int RECAL_BTN_W = 110, RECAL_BTN_H = 44;

// Release-hold control row: - / + buttons in RECAL's vertical band, value
// and caption in the gap between them.
static constexpr int REL_MINUS_BTN_X = 4,   REL_BTN_Y = 188;
static constexpr int REL_PLUS_BTN_X  = 150;
static constexpr int REL_BTN_W = 44, REL_BTN_H = 44;
static constexpr int REL_CAPTION_X = 56, REL_CAPTION_Y = 190;
static constexpr int REL_VALUE_X = 64, REL_VALUE_Y = 202;
static constexpr int REL_VALUE_W = 84, REL_VALUE_H = 18;

// Top-of-screen field rows (bottom button row above is unchanged).
static constexpr int UI_NODE_Y    = 4;    // "NODE n" + right-aligned ON/OFF
static constexpr int UI_TOUCH_X   = 200;  // ON/OFF clear rect: x200..316
static constexpr int UI_TOUCH_W   = 116;
static constexpr int UI_HOLD_Y    = 40;
static constexpr int UI_LINK_Y    = 62;
static constexpr int UI_DESTCAP_Y = 80;   // "Dest" caption
static constexpr int UI_DEST_Y    = 90;   // host:port, text size 2
static constexpr int UI_RX_Y      = 116;
static constexpr int UI_COMP_Y    = 128;

#if defined(TOUCH_CAP1203)
// Sensitivity row (CAP only) in the free band y=140..184, left side styled
// like the release-hold row; right side is the live SIGNAL/THR readout.
static constexpr int SENS_MINUS_BTN_X = 4,   SENS_BTN_Y = 140;
static constexpr int SENS_PLUS_BTN_X  = 150;
static constexpr int SENS_BTN_W = 44, SENS_BTN_H = 44;
static constexpr int SENS_CAPTION_X = 56, SENS_CAPTION_Y = 142;
static constexpr int SENS_VALUE_X = 64, SENS_VALUE_Y = 154;
static constexpr int SENS_VALUE_W = 84, SENS_VALUE_H = 18;
static constexpr int SIG_X = 202;               // signal readout column
static constexpr int SIG_CAPTION_Y = 142, SIG_LINE_Y = 154, SIG_PADS_Y = 174;
#endif

// -------------------------------- state -------------------------------------
static EthernetUDP udp;
static bool        ethHardwareOk = false;
static bool        dhcpActive    = false;  // true only when address came from DHCP
static uint32_t    txCount       = 0;      // OSC packets sent ok
static char        lastRxText[128] = "(none)";
static unsigned long lastOscMs    = 0;
static bool        oscSendPending = false; // deferred state-change send
static bool        lastOscOk      = true;  // last endPacket() result
static unsigned long lastStatusMs = 0;
static unsigned long lastErrMs    = 0;
static unsigned long lastUiMs     = 0;
// Loop timing (reset with each serial status line).
static unsigned long lastLoopUs   = 0;
static unsigned long loopMaxUs    = 0;
static uint32_t      loopCount    = 0;
static uint32_t      loopSlowCount = 0;

// touch state
static bool          touched          = false;  // debounced level
static bool          lastRawLevel     = false;  // last raw GPIO1 sample
static unsigned long rawSinceMs       = 0;      // when lastRawLevel last changed
static unsigned long lastChangeMs     = 0;      // time of last accepted change
static float         lastHoldSec      = 0.0f;   // duration of last completed touch
static unsigned long releaseHoldMs    = RELEASE_HOLD_DEFAULT_MS;
static Preferences   prefs;

#if defined(TOUCH_CAP1203)
// CAP1203 state: capOk gates delta reads; capRaw is the hysteresis output
// (pre-debounce) computed from the CS3 delta.
static bool          capOk          = false;
static bool          capRaw         = false;
static unsigned long lastCapPollMs  = 0;
static unsigned long lastCapRetryMs = 0;
// Chip-reset detector: config read back every CAP_CFG_CHECK_MS; capResets
// counts detected resets since boot (shown in the serial status line).
static unsigned long lastCapCfgCheckMs = 0;
static uint32_t      capResets         = 0;
// Debug trace ('d' over serial toggles capDebug): lastDbgRaw lets a raw
// change force a print; heartbeat every 1000 ms.
static bool          capDebug       = false;
static int           lastDbgRaw     = -1;
static unsigned long lastCapDbgMs   = 0;
// Live sensitivity: user-facing n in 1..32, persisted as "sensx"; capHwX is
// the hardware multiplier it maps to and capThr the CS3 threshold written.
static int           capSensX       = CAP_SENS_DEFAULT_X;
static int           capHwX         = CAP_SENS_DEFAULT_X;
static uint8_t       capThr         = 64;
// Last CS3 delta, read on every poll tick (drives capRaw, SIGNAL/THR, CAPDBG).
static int8_t        capDelta3      = 0;
static bool          capDeltaOk     = false;
// Noise-discarded samples ignored while ON (see capSample): run start time
// and a count reset with each serial status line.
static unsigned long capNoiseSinceMs = 0;
static unsigned long capNoiseFlagMs  = 0;
static bool          capNoiseFlagSeen = false;
static bool          capNoiseRun     = false;
static uint32_t      capNoiseCount   = 0;
#endif

// link status cache (Ethernet.linkStatus() is an SPI transaction; poll rarely)
static EthernetLinkStatus linkCache   = Unknown;
static unsigned long      linkCacheMs = 0;

// UI dirty-tracking: previous contents of each redrawn field
static int  prevTouchField = -1;      // -1 forces first draw
static char prevHoldField[40]  = "";
static char prevEthField[64]   = "";
static char prevRxField[160]   = "";
static int  prevCompField = -1;       // -1 forces first draw
static char prevRelField[16]   = "";
#if defined(TOUCH_CAP1203)
static char prevCapField[40]   = "";  // CAP1203 sensor-status field
static char prevSensField[16]  = "";  // sensitivity value field
static char prevSigField[32]   = "";  // "max/thr" signal field
static int  prevSigTouch       = -1;  // signal field colour state
static char prevPadsField[32]  = "";  // "L d M d R d" field
#endif

// ------------------------------ helpers -------------------------------------

static EthernetLinkStatus cachedLinkStatus(unsigned long now)
{
    if (ethHardwareOk && (linkCacheMs == 0 || now - linkCacheMs >= LINK_CACHE_MS)) {
        linkCache   = Ethernet.linkStatus();
        linkCacheMs = now;
    }
    return linkCache;
}

static const char *linkStatusName(EthernetLinkStatus s)
{
    switch (s) {
        case LinkON:  return "ON";
        case LinkOFF: return "OFF";
        default:      return "UNKNOWN";
    }
}

// The library's setRetransmissionTimeout/Count() use W5100 addresses (RTR
// 0x0017, RCR 0x0019), which on a W5500 land on SIR/SIMR and RTR's high byte,
// leaving the ARP timeout near 0.6 s. Write the W5500 common registers
// directly: RTR 0x0019-0x001A (100 us units, big-endian), RCR 0x001B, and
// clear SIMR 0x0018 in case the library calls already corrupted it.
// ARP/send timeout = RTR x (RCR + 1).
static void setW5500Retransmission(uint16_t ms, uint8_t count)
{
    uint16_t rtr = ms * 10;
    uint8_t buf[4] = {0x00, (uint8_t)(rtr >> 8), (uint8_t)rtr, count};
    SPI.beginTransaction(SPI_ETHERNET_SETTINGS);
    W5100.write(0x0018, buf, sizeof(buf));
    W5100.read(0x0018, buf, sizeof(buf));
    SPI.endTransaction();
    Serial.printf("W5500 RTR=%u (x100us) RCR=%u -> send timeout ~%u ms\n",
                  (unsigned)((buf[1] << 8) | buf[2]), buf[3],
                  (unsigned)(((buf[1] << 8) | buf[2]) * (buf[3] + 1) / 10));
}

static const char *hardwareStatusName()
{
    switch (Ethernet.hardwareStatus()) {
        case EthernetW5100: return "W5100";
        case EthernetW5200: return "W5200";
        case EthernetW5500: return "W5500";
        default:            return "NO HARDWARE";
    }
}

#if defined(TOUCH_CAP1203)
static bool capRead(uint8_t reg, uint8_t *val);  // defined in the touch section
#endif

static void formatMac(char *out, size_t len)
{
    uint8_t mac[6];
    Ethernet.MACAddress(mac);
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

// -------------------------------- OSC ----------------------------------------
// Minimal OSC 1.0 message: "/crt/<NODE_ID>/touch" ,i <int32>.
// Strings are NUL-terminated and zero-padded to a multiple of 4 (at least one
// NUL). For NODE_ID=1 the packet is exactly 24 bytes.
static size_t buildOscTouchPacket(uint8_t *buf, size_t cap, int32_t value)
{
    char addr[32];
    int addrLen = snprintf(addr, sizeof(addr), "/crt/%d/touch", NODE_ID);
    if (addrLen <= 0) return 0;

    size_t addrPad  = ((size_t)addrLen + 1 + 3) & ~3UL;  // string + >=1 NUL, /4
    size_t tagPad   = 4;                                  // ",i\0\0"
    size_t total    = addrPad + tagPad + 4;
    if (total > cap) return 0;

    memset(buf, 0, total);
    memcpy(buf, addr, addrLen);
    buf[addrPad]     = ',';   // type tag ",i" then padding
    buf[addrPad + 1] = 'i';
    buf[total - 4] = (uint8_t)(value >> 24);  // int32 big-endian
    buf[total - 3] = (uint8_t)(value >> 16);
    buf[total - 2] = (uint8_t)(value >> 8);
    buf[total - 1] = (uint8_t)(value);
    return total;
}

static void sendOscTouch()
{
    if (!ethHardwareOk) return;
    // With the cable out, endPacket() blocks for the W5500's ARP timeout and
    // would stall touch polling and the UI, so skip sends while link is OFF.
    if (cachedLinkStatus(millis()) == LinkOFF) {
        Serial.printf("OSC skipped (link off) /crt/%d/touch %d\n", NODE_ID,
                      touched ? 1 : 0);
        return;
    }

    uint8_t buf[64];
    size_t n = buildOscTouchPacket(buf, sizeof(buf), touched ? 1 : 0);
    int ok = 0;
    if (n > 0 && udp.beginPacket(UDP_HOST_IP, UDP_HOST_PORT) == 1) {
        udp.write(buf, n);
        ok = udp.endPacket();
    }
    lastOscOk = (ok == 1);
    if (ok == 1) txCount++;
    Serial.printf("OSC -> %s:%u /crt/%d/touch %d (%s)\n",
                  UDP_HOST_IP.toString().c_str(), UDP_HOST_PORT, NODE_ID,
                  touched ? 1 : 0, ok == 1 ? "ok" : "fail");
}

// ------------------------------ display -------------------------------------
// Static layout + the RECAL button; called once at boot and after recal.
// Field redraws below only repaint a field when its text actually changed.

static void uiDrawStatic()
{
    M5.Display.fillScreen(TFT_BLACK);

    // RECAL button, bottom-right.
    M5.Display.fillRect(RECAL_BTN_X, RECAL_BTN_Y, RECAL_BTN_W, RECAL_BTN_H,
                        TFT_DARKGREY);
    M5.Display.drawRect(RECAL_BTN_X, RECAL_BTN_Y, RECAL_BTN_W, RECAL_BTN_H,
                        TFT_WHITE);
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
    M5.Display.setCursor(RECAL_BTN_X + 22, RECAL_BTN_Y + 14);
    M5.Display.print("RECAL");

    // Release-hold - / + buttons, left of RECAL; the value itself is a
    // dirty-tracked field repainted in uiRefresh().
    M5.Display.fillRect(REL_MINUS_BTN_X, REL_BTN_Y, REL_BTN_W, REL_BTN_H,
                        TFT_DARKGREY);
    M5.Display.drawRect(REL_MINUS_BTN_X, REL_BTN_Y, REL_BTN_W, REL_BTN_H,
                        TFT_WHITE);
    M5.Display.fillRect(REL_PLUS_BTN_X, REL_BTN_Y, REL_BTN_W, REL_BTN_H,
                        TFT_DARKGREY);
    M5.Display.drawRect(REL_PLUS_BTN_X, REL_BTN_Y, REL_BTN_W, REL_BTN_H,
                        TFT_WHITE);
    M5.Display.setTextSize(3);
    M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
    M5.Display.setCursor(REL_MINUS_BTN_X + 14, REL_BTN_Y + 10);
    M5.Display.print("-");
    M5.Display.setCursor(REL_PLUS_BTN_X + 13, REL_BTN_Y + 10);
    M5.Display.print("+");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    M5.Display.setCursor(REL_CAPTION_X, REL_CAPTION_Y);
    M5.Display.print("RELEASE HOLD");

#if defined(TOUCH_CAP1203)
    // Sensitivity - / + row (mirrors the release-hold row above it) and the
    // SIGNAL/THR caption; the values are dirty-tracked fields in uiRefresh().
    M5.Display.fillRect(SENS_MINUS_BTN_X, SENS_BTN_Y, SENS_BTN_W, SENS_BTN_H,
                        TFT_DARKGREY);
    M5.Display.drawRect(SENS_MINUS_BTN_X, SENS_BTN_Y, SENS_BTN_W, SENS_BTN_H,
                        TFT_WHITE);
    M5.Display.fillRect(SENS_PLUS_BTN_X, SENS_BTN_Y, SENS_BTN_W, SENS_BTN_H,
                        TFT_DARKGREY);
    M5.Display.drawRect(SENS_PLUS_BTN_X, SENS_BTN_Y, SENS_BTN_W, SENS_BTN_H,
                        TFT_WHITE);
    M5.Display.setTextSize(3);
    M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
    M5.Display.setCursor(SENS_MINUS_BTN_X + 14, SENS_BTN_Y + 10);
    M5.Display.print("-");
    M5.Display.setCursor(SENS_PLUS_BTN_X + 13, SENS_BTN_Y + 10);
    M5.Display.print("+");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    M5.Display.setCursor(SENS_CAPTION_X, SENS_CAPTION_Y);
    M5.Display.print("SENSITIVITY");
    M5.Display.setCursor(SIG_X, SIG_CAPTION_Y);
    M5.Display.print("SIGNAL / THR");
#endif

    // "NODE n" and the OSC destination are constant; draw once.
    M5.Display.setTextSize(4);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
    M5.Display.setCursor(4, UI_NODE_Y);
    M5.Display.printf("NODE %d", NODE_ID);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    M5.Display.setCursor(4, UI_DESTCAP_Y);
    M5.Display.print("Dest");
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
    M5.Display.setCursor(4, UI_DEST_Y);
    M5.Display.printf("%s:%u", UDP_HOST_IP.toString().c_str(), UDP_HOST_PORT);

    // Force all dynamic fields to repaint once.
    prevTouchField = -1;
    prevHoldField[0] = '\0';
    prevEthField[0]  = '\0';
    prevRxField[0]   = '\0';
    prevCompField    = -1;
    prevRelField[0]  = '\0';
#if defined(TOUCH_CAP1203)
    prevCapField[0]  = '\0';
    prevSensField[0] = '\0';
    prevSigField[0]  = '\0';
    prevSigTouch     = -1;
    prevPadsField[0] = '\0';
#endif
}

// Repaint one single-line field: clear its rect, then print.
static void drawField(int x, int y, int w, int h, int textSize,
                      uint16_t fg, const char *text)
{
    M5.Display.fillRect(x, y, w, h, TFT_BLACK);
    M5.Display.setTextSize(textSize);
    M5.Display.setTextColor(fg, TFT_BLACK);
    M5.Display.setCursor(x, y);
    M5.Display.print(text);
}

static void uiRefresh(unsigned long now)
{
    // Touch ON/OFF, right-aligned in the NODE row (ends at x=316).
    // Only repaints on state change.
    int touchField = touched ? 1 : 0;
    if (touchField != prevTouchField) {
        prevTouchField = touchField;
        M5.Display.fillRect(UI_TOUCH_X, UI_NODE_Y, UI_TOUCH_W, 32, TFT_BLACK);
        M5.Display.setTextSize(4);
        M5.Display.setTextColor(touched ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
        M5.Display.setCursor(touched ? 268 : 244, UI_NODE_Y);
        M5.Display.print(touched ? "ON" : "OFF");
    }

    // Hold time while touched, last completed hold otherwise.
    char hold[40];
    if (touched) {
        snprintf(hold, sizeof(hold), "Hold: %.1f s",
                 (now - lastChangeMs) / 1000.0f);
    } else {
        snprintf(hold, sizeof(hold), "Last hold: %.1f s", lastHoldSec);
    }
    if (strcmp(hold, prevHoldField) != 0) {
        strcpy(prevHoldField, hold);
        drawField(4, UI_HOLD_Y, 250, 16, 2, TFT_WHITE, hold);
    }

    // Link/IP, or the no-hardware notice.
    char eth[64];
    if (ethHardwareOk) {
        snprintf(eth, sizeof(eth), "Link:%s  IP:%s",
                 linkStatusName(cachedLinkStatus(now)),
                 Ethernet.localIP().toString().c_str());
    } else {
        snprintf(eth, sizeof(eth), "W5500 NOT DETECTED");
    }
    if (strcmp(eth, prevEthField) != 0) {
        strcpy(prevEthField, eth);
        drawField(4, UI_LINK_Y, 316, 16, 2,
                  ethHardwareOk ? TFT_LIGHTGREY : TFT_RED, eth);
    }

    // Last received UDP text.
    char rx[160];
    snprintf(rx, sizeof(rx), "RX: %.100s", lastRxText);
    if (strcmp(rx, prevRxField) != 0) {
        strcpy(prevRxField, rx);
        drawField(4, UI_RX_Y, 316, 8, 1, TFT_YELLOW, rx);
    }

    // Computer reachability: did the last OSC send to the host succeed?
    if (ethHardwareOk) {
        int compField = lastOscOk ? 1 : 0;
        if (compField != prevCompField) {
            prevCompField = compField;
            drawField(4, UI_COMP_Y, 150, 8, 1,
                      lastOscOk ? TFT_GREEN : TFT_RED,
                      lastOscOk ? "Computer: OK" : "Computer: Fail");
        }
    }

    // Release-hold value between the - / + buttons.
    char rel[16];
    snprintf(rel, sizeof(rel), "%.2fs", releaseHoldMs / 1000.0f);
    if (strcmp(rel, prevRelField) != 0) {
        strcpy(prevRelField, rel);
        drawField(REL_VALUE_X, REL_VALUE_Y, REL_VALUE_W, REL_VALUE_H,
                  2, TFT_WHITE, rel);
    }

#if defined(TOUCH_CAP1203)
    // CAP1203 sensor status on the UI_COMP_Y row, right half (x=160).
    char cap[40];
    if (capOk) {
        snprintf(cap, sizeof(cap), "CAP1203: OK CS3=%d", capRaw ? 1 : 0);
    } else {
        snprintf(cap, sizeof(cap), "CAP1203: NOT FOUND");
    }
    if (strcmp(cap, prevCapField) != 0) {
        strcpy(prevCapField, cap);
        drawField(160, UI_COMP_Y, 156, 8, 1, capOk ? TFT_GREEN : TFT_RED, cap);
    }

    // Sensitivity value between the - / + buttons.
    char sens[16];
    snprintf(sens, sizeof(sens), "%dx", capSensX);
    if (strcmp(sens, prevSensField) != 0) {
        strcpy(prevSensField, sens);
        drawField(SENS_VALUE_X, SENS_VALUE_Y, SENS_VALUE_W, SENS_VALUE_H,
                  2, TFT_WHITE, sens);
    }

    // Live signal readout from the delta cached by the last poll tick.
    char sig[32];
    if (!capOk) {
        snprintf(sig, sizeof(sig), "--/--");
    } else if (!capDeltaOk) {
        snprintf(sig, sizeof(sig), "--");
    } else {
        int m = capDelta3;
        if (m < 0) m = 0;  // deltas below the baseline clamp to 0 for display
        snprintf(sig, sizeof(sig), "%d/%d", m, (int)capThr);
    }
    int sigTouch = touched ? 1 : 0;
    if (strcmp(sig, prevSigField) != 0 || sigTouch != prevSigTouch) {
        strcpy(prevSigField, sig);
        prevSigTouch = sigTouch;
        drawField(SIG_X, SIG_LINE_Y, 316 - SIG_X, 18, 2,
                  touched ? TFT_GREEN : TFT_WHITE, sig);
    }
    char pads[32];
    snprintf(pads, sizeof(pads), "hw %dx thr %u", capHwX, capThr);
    if (strcmp(pads, prevPadsField) != 0) {
        strcpy(prevPadsField, pads);
        drawField(SIG_X, SIG_PADS_Y, 316 - SIG_X, 8, 1, TFT_LIGHTGREY, pads);
    }
#endif
}

// ------------------------------ touch ----------------------------------------

#if defined(TOUCH_CAP1203)
// ---- minimal CAP1203 driver over M5.Ex_I2C ----

// 1-byte register read/write; both return bool so comms errors are visible
// (readRegister8 can't signal failure, so it is not used).
static bool capRead(uint8_t reg, uint8_t *val)
{
    return M5.Ex_I2C.readRegister(CAP1203_ADDR, reg, val, 1, CAP_I2C_FREQ);
}
static bool capWrite(uint8_t reg, uint8_t val)
{
    return M5.Ex_I2C.writeRegister8(CAP1203_ADDR, reg, val, CAP_I2C_FREQ);
}

// Clear the INT bit (MAIN_CONTROL bit0). SENSOR_INPUT_STATUS bits are
// latched until INT is cleared and re-assert while a touch is still present.
static bool capClearInt()
{
    uint8_t m;
    return capRead(CAP_REG_MAIN_CONTROL, &m) &&
           capWrite(CAP_REG_MAIN_CONTROL, (uint8_t)(m & ~0x01));
}

// OFF threshold for the hysteresis: capThr minus CAP_HYST_PCT (>= 1 count).
static int capThrOff()
{
    int off = capThr - (capThr * CAP_HYST_PCT + 50) / 100;
    if (off >= capThr) off = capThr - 1;
    return off < 1 ? 1 : off;
}

// Read the CS3 delta (a single I2C transaction) and run the hysteresis. The
// chip's own latched status bit is not used: it needs a status read plus an
// INT-clear read/write each poll and has no OFF hysteresis.
// While ON, a delta of exactly 0 costs one NOISE_FLAG read and the sample is
// ignored (state held) during the grace window or while the CS3 flag is
// fresh, for at most CAP_NOISE_HOLD_MAX_MS in a row. A real release ramps
// down through the OFF threshold with nonzero deltas and is unaffected.
static bool capSample()
{
    uint8_t d = 0;
    capDeltaOk = capRead(CAP_REG_DELTA1 + 2, &d);
    if (!capDeltaOk) return false;
    capDelta3 = (int8_t)d;
    if (capRaw && capDelta3 == 0) {
        unsigned long now = millis();
        uint8_t nz = 0;
        if (!capNoiseRun) {
            capNoiseRun = true;
            capNoiseSinceMs = now;
            capNoiseFlagSeen = false;
        }
        if (capRead(CAP_REG_NOISE_FLAG, &nz) && (nz & CAP_PAD_MASK)) {
            capNoiseFlagSeen = true;
            capNoiseFlagMs = now;
        }
        unsigned long age = now - capNoiseSinceMs;
        if (age < CAP_NOISE_HOLD_MAX_MS &&
            (age < CAP_NOISE_GRACE_MS ||
             (capNoiseFlagSeen && now - capNoiseFlagMs < CAP_NOISE_FLAG_MS))) {
            capNoiseCount++;
            return true;
        }
    }
    capNoiseRun = false;
    capRaw = capDelta3 >= (capRaw ? capThrOff() : (int)capThr);
    return true;
}

// Re-seed the hysteresis from a fresh sample (after init / recalibration).
static void capReseed()
{
    capRaw = false;
    capNoiseRun = false;
    if (capOk) capSample();
}

// Map a multiplier (1,2,4,...,128) to the SENSITIVITY register value:
// DELTA_SENSE in bits6:4 (128x->0, 64x->1, ..., 1x->7), BASE_SHIFT kept at
// the chip default 0xF in bits3:0.
static uint8_t capSensReg(int x)
{
    int code = 7;
    for (int m = 1; m < x && code > 0; m <<= 1) code--;
    return (uint8_t)((code << 4) | 0x0F);
}

// Persist capSensX to flash (Preferences namespace "touch", key "sensx").
static void saveCapSensitivity()
{
    prefs.begin("touch", false);
    prefs.putUChar("sensx", (uint8_t)capSensX);
    prefs.end();
}

// Map the user-facing sensitivity n (1..32) onto the hardware. Effective
// sensitivity is multiplier/threshold, and DELTA_SENSE only comes in
// power-of-two steps — so n uses the smallest power-of-two multiplier >= n
// and raises the CS3 touch threshold to emulate the steps in between:
//   n   1   2   3   4   5   6   7   8   9  10  11  12  13  14  15  16
//   hw  1   2   4   4   8   8   8   8  16  16  16  16  16  16  16  16
//   thr 64  64  85  64 102  85  73  64 114 102  93  85  79  73  68  64
//   n  17  18  19  20  21  22  23  24  25  26  27  28  29  30  31  32
//   hw 32  32  32  32  32  32  32  32  32  32  32  32  32  32  32  32
//   thr120 114 108 102  98  93  89  85  82  79  76  73  71  68  66  64
static void capSensMap(int n, int *hwX, uint8_t *thr)
{
    int hw = 1;
    while (hw < n) hw <<= 1;                     // smallest power of two >= n
    int t = (int)(64.0f * hw / n + 0.5f);        // round(64.0 * hwX / n)
    if (t < 1) t = 1;
    if (t > 127) t = 127;
    *hwX = hw;
    *thr = (uint8_t)t;
}

// Apply a new sensitivity n (clamped to 1..32): no-op when unchanged, write
// SENSITIVITY + CS3 threshold when the chip is up, log + persist.
static void setCapSensitivity(int n)
{
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    if (n == capSensX) return;
    capSensX = n;
    int hwX; uint8_t thr;
    capSensMap(capSensX, &hwX, &thr);
    capHwX = hwX;
    capThr = thr;
    bool ok = capOk &&
        capWrite(CAP_REG_SENSITIVITY, capSensReg(hwX)) &&
        capWrite(CAP_REG_THRESH1 + 2, thr);
    Serial.printf("Sensitivity = %dx (hw %dx reg 0x1F=0x%02X, thr %u) %s\n",
                  capSensX, hwX, capSensReg(hwX), thr, ok ? "ok" : "fail");
    saveCapSensitivity();
}

// Chip recalibration command: set the CALIBRATE bit(s) of the enabled pad(s)
// (CAP_PAD_MASK; a disabled input's bit may never clear), then poll until the
// chip clears them (cal done) or ~600 ms passes. Clears INT afterwards.
static bool capCalibrate()
{
    if (!capWrite(CAP_REG_CALIBRATE, CAP_PAD_MASK)) {
        Serial.println("CAP1203 calibrate: write failed");
        return false;
    }
    unsigned long start = millis();
    bool done = false;
    while (millis() - start < 600) {
        uint8_t v = 0;
        if (!capRead(CAP_REG_CALIBRATE, &v)) {
            Serial.println("CAP1203 calibrate: read failed");
            return false;
        }
        if ((v & CAP_PAD_MASK) == 0) { done = true; break; }
        delay(20);
    }
    Serial.printf("CAP1203 calibrate %s\n", done ? "done" : "TIMEOUT");
    capClearInt();
    return done;
}

// Detect and configure the chip; includes the power-up calibration.
// Returns false if the chip doesn't answer or PROD_ID isn't 0x6D.
static bool capInit()
{
    uint8_t prod = 0, mfr = 0, rev = 0;
    bool ok = capRead(CAP_REG_PROD_ID, &prod) &&
              capRead(CAP_REG_MFR_ID, &mfr) &&
              capRead(CAP_REG_REVISION, &rev);
    Serial.printf("CAP1203 id: PROD=0x%02X MFR=0x%02X REV=0x%02X\n",
                  prod, mfr, rev);
    if (!ok || prod != 0x6D) {
        Serial.println("CAP1203: not detected (PROD_ID mismatch)");
        return false;
    }

    // Sensitivity: user value n (1..32) emulated via hw multiplier + the CS3
    // threshold (see capSensMap). Applied on every init, including re-init
    // after the chip is lost.
    int hwX; uint8_t thr;
    capSensMap(capSensX, &hwX, &thr);
    capHwX = hwX;
    capThr = thr;
    ok = capWrite(CAP_REG_SENSITIVITY, capSensReg(hwX)) &&
         capWrite(CAP_REG_THRESH1 + 2, thr);
    // Faster sensing cycle: 0x24 = 0x38 keeps 8 averages and the 1.28 ms
    // sample time but shortens CYCLE_TIME to 35 ms (from the 70 ms default)
    // to cut touch latency; only one channel is sampled anyway.
    ok = ok && capWrite(CAP_REG_AVG_SAMP, 0x38);
    // MAX_DUR_EN off: a long hold must never be auto-recalibrated away
    // (the piece expects 5-minute holds).
    uint8_t cfg = 0;
    ok = ok && capRead(CAP_REG_CONFIG, &cfg) &&
         capWrite(CAP_REG_CONFIG, (uint8_t)(cfg & ~0x08));
    // MULT_BLK_EN off: multi-touch blocking would suppress a palm covering
    // pads; the default (0x80) would block it entirely.
    ok = ok && capWrite(CAP_REG_MULT_TOUCH, 0x00);
    // Enable CS3 only (CAP_PAD_MASK): CS1/CS2 are not wired.
    ok = ok && capWrite(CAP_REG_INPUT_ENABLE, CAP_PAD_MASK);

    uint8_t c20 = 0, c2a = 0, c1f = 0;
    ok = ok && capRead(CAP_REG_CONFIG, &c20) &&
         capRead(CAP_REG_MULT_TOUCH, &c2a) &&
         capRead(CAP_REG_SENSITIVITY, &c1f);
    Serial.printf("CAP1203 cfg: 0x20=0x%02X 0x2A=0x%02X 0x1F=0x%02X\n",
                  c20, c2a, c1f);
    if (!ok) {
        Serial.println("CAP1203: config failed");
        return false;
    }

    // Diagnostic reads for the log/debug trace: thresholds (0x32 should read
    // back the value just written), averaging/CONFIG_2/noise-threshold.
    // Non-fatal if they fail.
    uint8_t t1 = 0, t2 = 0, t3 = 0;
    capRead(CAP_REG_THRESH1, &t1);
    capRead(CAP_REG_THRESH1 + 1, &t2);
    capRead(CAP_REG_THRESH1 + 2, &t3);
    uint8_t avg = 0, cfg2 = 0, nthr = 0;
    capRead(CAP_REG_AVG_SAMP, &avg);
    capRead(CAP_REG_CONFIG2, &cfg2);
    capRead(CAP_REG_NOISE_THRESH, &nthr);
    Serial.printf("CAP1203 thresholds: %u %u %u, 0x24=0x%02X 0x44=0x%02X "
                  "0x38=0x%02X\n", t1, t2, t3, avg, cfg2, nthr);

    capCalibrate();   // power-up calibration (hands must be off)
    capClearInt();
    Serial.println("CAP1203: init OK");
    return true;
}

static void capDebugTrace(unsigned long now);  // defined below

// Rate-limited chip service, called from pollTouch: sample the CS3 delta
// every CAP_POLL_MS; when the chip is gone retry capInit() every CAP_RETRY_MS.
static void capService(unsigned long now)
{
    if (!capOk) {
        capRaw = false;
        capDeltaOk = false;
        if (now - lastCapRetryMs >= CAP_RETRY_MS) {
            lastCapRetryMs = now;
            capOk = capInit();  // logs once per retry, not per loop
            capReseed();
        }
        return;
    }
    // Chip-reset detector: INPUT_ENABLE (reset default 0x07, ours 0x04) and
    // AVG_SAMP (default 0x39, ours 0x38) revert if the CAP1203 power-cycles,
    // e.g. its supply dipping on touch. SENSITIVITY alone can't tell: at 32x
    // ours equals the default 0x2F. On mismatch log it and re-init.
    if (now - lastCapCfgCheckMs >= CAP_CFG_CHECK_MS) {
        lastCapCfgCheckMs = now;
        uint8_t en = 0, avg = 0, sens = 0;
        if (capRead(CAP_REG_INPUT_ENABLE, &en) &&
            capRead(CAP_REG_AVG_SAMP, &avg) &&
            capRead(CAP_REG_SENSITIVITY, &sens) &&
            (en != CAP_PAD_MASK || avg != 0x38 ||
             sens != capSensReg(capHwX))) {
            capResets++;
            Serial.printf("CAP1203 RESET DETECTED #%lu t=%lu: 0x21=0x%02X "
                          "0x24=0x%02X 0x1F=0x%02X (expected 0x%02X 0x38 "
                          "0x%02X) touched=%d d3=%d - re-init\n",
                          (unsigned long)capResets, now, en, avg, sens,
                          CAP_PAD_MASK, capSensReg(capHwX), touched ? 1 : 0,
                          capDelta3);
            capOk = capInit();
            capReseed();
            return;
        }
    }
    if (now - lastCapPollMs >= CAP_POLL_MS) {
        lastCapPollMs = now;
        if (capSample()) {
            if (capDebug) capDebugTrace(now);
        } else {
            capOk  = false;
            capRaw = false;
            Serial.println("CAP1203 lost - retrying init periodically");
        }
    }
}

// Debug trace for diagnosing touch latency: on every poll tick (capDebug
// on), use the just-read CS3 delta plus GENERAL_STATUS/NOISE_FLAG and print
// only when something is interesting — |d3|>=3, nonzero noise, a raw change,
// or the 1 s heartbeat. Failed debug reads just skip the line (capOk
// untouched). GENERAL_STATUS INT stays latched now that the status register
// isn't polled, so only its other bits trigger a print.
static void capDebugTrace(unsigned long now)
{
    uint8_t gs = 0, nz = 0;
    if (!capRead(CAP_REG_GEN_STATUS, &gs) ||
        !capRead(CAP_REG_NOISE_FLAG, &nz)) {
        return;
    }
    int d3 = capDelta3;
    bool rawChanged = ((capRaw ? 1 : 0) != lastDbgRaw);
    bool heartbeat  = (now - lastCapDbgMs >= 1000);
    if (d3 >= 3 || d3 <= -3 || (gs & ~0x01) != 0 || nz != 0 || rawChanged ||
        heartbeat) {
        lastCapDbgMs = now;
        lastDbgRaw   = capRaw ? 1 : 0;
        Serial.printf("CAPDBG t=%lu d3=%d raw=%d gs=0x%02X nz=0x%02X "
                      "thr=%u/%d hw=%dx\n", now, d3, lastDbgRaw,
                      gs, nz, capThr, capThrOff(), capHwX);
    }
}
#endif  // TOUCH_CAP1203

// Raw touch level from whichever sensor this build uses. CAP1203 returns the
// hysteresis output of the last polled CS3 delta; AT42QT1011 reads GPIO1
// (the chip applies its own hysteresis).
static bool readTouchRaw()
{
#if defined(TOUCH_CAP1203)
    return capOk && capRaw;
#else
    return digitalRead(PIN_TOUCH_OUT) == HIGH;
#endif
}

static void recalibrate(const char *source);

// Read the sensor and run the debounce. A raw HIGH is accepted after
// TOUCH_ON_DEBOUNCE_MS; a raw LOW must hold for TOUCH_OFF_DEBOUNCE_MS plus
// releaseHoldMs, so a touch keeps reporting ON (screen + OSC unchanged)
// while the release hold is pending. Any raw change restarts the window.
static void pollTouch(unsigned long now)
{
#if defined(TOUCH_CAP1203)
    capService(now);  // I2C poll / init retry, rate-limited internally
#endif
    bool raw = readTouchRaw();
    if (raw != lastRawLevel) {
        lastRawLevel = raw;
        rawSinceMs   = now;
    }
    unsigned long need = raw ? TOUCH_ON_DEBOUNCE_MS
                             : TOUCH_OFF_DEBOUNCE_MS + releaseHoldMs;
    if (raw != touched && (now - rawSinceMs) >= need) {
        touched      = raw;
        float heldSec = (now - lastChangeMs) / 1000.0f;
        lastChangeMs = now;
        if (touched) {
#if defined(TOUCH_CAP1203)
            Serial.printf("TOUCH ON (d3=%d thr=%u)\n", capDelta3, capThr);
#else
            Serial.println("TOUCH ON");
#endif
        } else {
            lastHoldSec = heldSec;
#if defined(TOUCH_CAP1203)
            Serial.printf("TOUCH OFF (held %.2f s, d3=%d off<%d)\n",
                          lastHoldSec, capDelta3, capThrOff());
#else
            Serial.printf("TOUCH OFF (held %.2f s)\n", lastHoldSec);
#endif
        }
        oscSendPending = true;
    }
#if defined(TOUCH_CAP1203)
    // A touch on this long is suspect (see CAP_STUCK_MS). recalibrate()
    // re-seeds lastChangeMs, so this cannot fire continuously.
    if (touched && (now - lastChangeMs) >= CAP_STUCK_MS) {
        Serial.printf("STUCK ON for %lu s - forcing recal\n",
                      (now - lastChangeMs) / 1000);
        recalibrate("stuck");
    }
#endif
}

// Persist releaseHoldMs to flash (Preferences namespace "touch", key "relms").
static void saveReleaseHold()
{
    prefs.begin("touch", false);
    prefs.putULong("relms", releaseHoldMs);
    prefs.end();
}

// Clamp, apply, persist and log a new release hold. No-op when unchanged.
static void setReleaseHold(long ms)
{
    if (ms < 0) ms = 0;
    if (ms > (long)RELEASE_HOLD_MAX_MS) ms = (long)RELEASE_HOLD_MAX_MS;
    if ((unsigned long)ms == releaseHoldMs) return;
    releaseHoldMs = (unsigned long)ms;
    saveReleaseHold();
    Serial.printf("Release hold = %lu ms\n", releaseHoldMs);
}

// Recalibrate the touch sensor. AT42QT1011: power-cycle via GPIO2 (blocks
// ~700 ms). CAP1203: I2C recalibration command. Called from the RECAL button
// on the touchscreen or the UDP "recal" command.
static void recalibrate(const char *source)
{
    Serial.printf("RECAL start (source: %s)\n", source);

    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setTextSize(3);
    M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
    M5.Display.setCursor(10, 80);
    M5.Display.println("RECALIBRATING");
    M5.Display.setTextSize(2);
    M5.Display.setCursor(10, 130);
    M5.Display.println("keep hands off");

    bool wasTouched = touched;

#if defined(TOUCH_CAP1203)
    if (!capOk) capInit();      // try to recover a missing chip first
    if (capOk) capCalibrate();  // chip recalibration command
    capReseed();
#else
    // The only place GPIO2 is ever driven LOW.
    digitalWrite(PIN_TOUCH_PWR, LOW);
    delay(TOUCH_RECAL_OFF_MS);
    digitalWrite(PIN_TOUCH_PWR, HIGH);
    delay(TOUCH_POWERUP_MS);  // sensor re-calibrates during this window
#endif

    // Re-seed both raw and debounced state from the post-recal level.
    unsigned long now = millis();
    bool raw = readTouchRaw();
    lastRawLevel = raw;
    rawSinceMs   = now;
    touched      = raw;
    if (touched != wasTouched) {
        lastChangeMs = now;
        oscSendPending = true;  // state changed while we were recalibrating
    }
    Serial.printf("RECAL done, OUT=%s\n", raw ? "HIGH" : "LOW");

    uiDrawStatic();  // repaint the whole UI (full-screen was overwritten)
}

// Case-insensitive compare of a packet payload to "recal" after trimming
// whitespace/CR/LF (nc appends a newline).
static bool isRecalCommand(const char *text)
{
    const char *cmd = "recal";
    // skip leading whitespace
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    size_t i = 0;
    while (cmd[i] && text[i] &&
           (char)tolower((unsigned char)text[i]) == cmd[i]) {
        i++;
    }
    if (cmd[i] != '\0') return false;
    // remainder must be nothing or trailing whitespace
    while (text[i]) {
        if (text[i] != ' ' && text[i] != '\t' &&
            text[i] != '\r' && text[i] != '\n') {
            return false;
        }
        i++;
    }
    return true;
}

// Parse "rel <ms>" (case-insensitive, same whitespace tolerance as
// isRecalCommand). On match returns true and writes the parsed value;
// the caller clamps it to the valid range.
static bool parseReleaseCommand(const char *text, unsigned long *outMs)
{
    // skip leading whitespace
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    if ((char)tolower((unsigned char)text[0]) != 'r' ||
        (char)tolower((unsigned char)text[1]) != 'e' ||
        (char)tolower((unsigned char)text[2]) != 'l') {
        return false;
    }
    text += 3;
    if (*text != ' ' && *text != '\t') return false;  // require "rel <ms>"
    while (*text == ' ' || *text == '\t') text++;
    if (!isdigit((unsigned char)*text)) return false;
    unsigned long v = 0;
    while (isdigit((unsigned char)*text)) {
        v = v * 10 + (unsigned long)(*text - '0');
        if (v > 1000000UL) return false;  // absurd; don't let it wrap
        text++;
    }
    // remainder must be nothing or trailing whitespace
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    if (*text != '\0') return false;
    *outMs = v;
    return true;
}

#if defined(TOUCH_CAP1203)
// Parse "sens <x>" (case-insensitive, same whitespace tolerance as
// "rel <ms>"). On match returns true and writes the parsed value; the
// caller validates it is an integer in 1..32.
static bool parseSensCommand(const char *text, int *outX)
{
    // skip leading whitespace
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    if ((char)tolower((unsigned char)text[0]) != 's' ||
        (char)tolower((unsigned char)text[1]) != 'e' ||
        (char)tolower((unsigned char)text[2]) != 'n' ||
        (char)tolower((unsigned char)text[3]) != 's') {
        return false;
    }
    text += 4;
    if (*text != ' ' && *text != '\t') return false;  // require "sens <x>"
    while (*text == ' ' || *text == '\t') text++;
    if (!isdigit((unsigned char)*text)) return false;
    long v = 0;
    while (isdigit((unsigned char)*text)) {
        v = v * 10 + (*text - '0');
        if (v > 1000000L) return false;  // absurd; don't let it wrap
        text++;
    }
    // remainder must be nothing or trailing whitespace
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        text++;
    }
    if (*text != '\0') return false;
    *outX = (int)v;
    return true;
}
#endif

// -------------------------------- setup -------------------------------------

#include "ethernet_update.h"

void setup()
{
    auto cfg = M5.config();
    cfg.output_power = !POWER_FROM_POE;  // see POWER_FROM_POE above
    // Keep the external RTC/IMU probes off so M5.begin() only does
    // Ex_I2C.setPort(...) and never initialises the I2C driver on GPIO1/2,
    // which we need as plain GPIO for the touch sensor.
    cfg.external_rtc = false;
    cfg.external_imu = false;
    M5.begin(cfg);

    Serial.begin(115200);
    // Give the USB CDC host up to ~2 s to attach, but never block forever.
    unsigned long serialWaitStart = millis();
    while (!Serial && (millis() - serialWaitStart < 2000)) {
        delay(10);
    }

    Serial.println();
#if defined(TOUCH_CAP1203)
    Serial.println("=== CoreS3 W5500 + CAP1203 touch ===");
#else
    Serial.println("=== CoreS3 W5500 + AT42QT1011 touch ===");
#endif
    Serial.printf("NODE_ID %d\n", NODE_ID);
    Serial.printf("Ex_I2C: port=%d SDA=%d SCL=%d (setPort only, driver not "
                  "started because external_rtc/imu=false)\n",
                  (int)M5.Ex_I2C.getPort(), M5.Ex_I2C.getSDA(),
                  M5.Ex_I2C.getSCL());
    // Defensive: if the driver ever did get initialised it would leave
    // SDA/SCL as INPUT_PULLUP on release(); calling it before our pinMode()
    // calls guarantees our GPIO1/GPIO2 config is last and wins.
    M5.Ex_I2C.release();
#if defined(TOUCH_CAP1203)
    // CAP1203 build: now actually start the I2C driver on Port A.
    // begin(port, sda, scl) with PIN_CAP_SDA / PIN_CAP_SCL.
    // The internal bus uses I2C_NUM_1, so I2C_NUM_0 is free.
    bool exI2cOk = M5.Ex_I2C.begin(I2C_NUM_0, PIN_CAP_SDA, PIN_CAP_SCL);
    Serial.printf("Ex_I2C begin port=0 SDA=%d SCL=%d -> %s\n",
                  PIN_CAP_SDA, PIN_CAP_SCL, exI2cOk ? "ok" : "fail");
#endif

    uiDrawStatic();

    // ---- W5500 bring-up (unchanged sequence) ----
    // W5500 SPI bus. CS is managed by the Ethernet library via init(); pass
    // -1 here so the SPI driver does not claim a CS line.
    SPI.begin(PIN_ETH_SCK, PIN_ETH_MISO, PIN_ETH_MOSI, -1);
    Ethernet.init(PIN_ETH_CS);

    // Hard reset pulse on the W5500: low ~50 ms, then wait ~200 ms for it
    // to come out of reset before touching registers.
    pinMode(PIN_ETH_RST, OUTPUT);
    digitalWrite(PIN_ETH_RST, LOW);
    delay(50);
    digitalWrite(PIN_ETH_RST, HIGH);
    delay(200);

    // Try DHCP first; begin() also performs chip detection internally.
    int dhcpResult = Ethernet.begin(ETH_MAC, DHCP_TIMEOUT_MS,
                                    DHCP_RESPONSE_TIMEOUT_MS);

    Serial.printf("W5500 hardware status: %s\n", hardwareStatusName());

    if (Ethernet.hardwareStatus() == EthernetNoHardware) {
        // Not fatal: touch/UI/RECAL keep running without the network.
        Serial.println("W5500 NOT DETECTED - check seating/pins");
    } else {
        ethHardwareOk = true;
        if (dhcpResult == 0) {
            Serial.println("DHCP failed - falling back to static IP");
            Ethernet.begin(ETH_MAC, STATIC_IP, STATIC_DNS, STATIC_GATEWAY,
                           STATIC_SUBNET);
            dhcpActive = false;
        } else {
            dhcpActive = true;
        }
        // A send to a host that doesn't answer ARP blocks endPacket() until the
        // W5500 gives up: default 200 ms x 8 retries ~ 1.8 s. Cap it at ~150 ms.
        // Set after the last begin() so no chip init can reset the registers.
        if (Ethernet.hardwareStatus() == EthernetW5500) {
            setW5500Retransmission(ETH_RETRANS_TIMEOUT_MS, ETH_RETRANS_COUNT);
        } else {
            Ethernet.setRetransmissionTimeout(ETH_RETRANS_TIMEOUT_MS);
            Ethernet.setRetransmissionCount(ETH_RETRANS_COUNT);
        }
        if (udp.begin(UDP_LISTEN_PORT) != 1) {
            Serial.println("WARNING: udp.begin() failed - no free socket");
        }
        updateServer.begin();
        Serial.println("Signed Ethernet updates listening TCP :9002");
        Serial.printf("Mode: %s, IP: %s, listening UDP :%u\n",
                      dhcpActive ? "DHCP" : "STATIC",
                      Ethernet.localIP().toString().c_str(), UDP_LISTEN_PORT);
        Serial.printf("OSC target: %s:%u\n", UDP_HOST_IP.toString().c_str(),
                      UDP_HOST_PORT);
    }

    // ---- release-hold setting (persisted in flash) ----
    prefs.begin("touch", true);  // read-only
    releaseHoldMs = prefs.getULong("relms", RELEASE_HOLD_DEFAULT_MS);
#if defined(TOUCH_CAP1203)
    int sensx = prefs.getUChar("sensx", CAP_SENS_DEFAULT_X);
    // Accept any stored 1..32; legacy power-of-two values above 32 clamp to
    // 32; anything else invalid falls back to the default.
    if (sensx >= 1 && sensx <= 32) {
        capSensX = sensx;
    } else if (sensx == 64 || sensx == 128) {
        capSensX = 32;
    } else {
        capSensX = CAP_SENS_DEFAULT_X;
    }
    Serial.printf("CAP sensitivity loaded: %dx\n", capSensX);
#endif
    prefs.end();
    if (releaseHoldMs > RELEASE_HOLD_MAX_MS) {
        releaseHoldMs = RELEASE_HOLD_DEFAULT_MS;
    }
    Serial.printf("Release hold loaded: %lu ms\n", releaseHoldMs);

    // ---- touch sensor bring-up ----
    // The sensor calibrates at power-up: nothing may touch the pad now.
    Serial.println("Keep hands off the pad (touch sensor calibrating)");
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
    M5.Display.setCursor(4, 170);
    M5.Display.print("Keep hands off the pad");

    bool level;
#if defined(TOUCH_CAP1203)
    // CAP1203: capInit() includes the power-up calibration. If the chip is
    // missing, capOk stays false and the loop retries every CAP_RETRY_MS.
    capOk = capInit();
    capReseed();
    level = readTouchRaw();
    Serial.printf("CAP1203 at boot: CS3=%d d3=%d thr=%u off<%d\n",
                  level ? 1 : 0, capDelta3, capThr, capThrOff());
    Serial.println("Send 'd' over serial to toggle CAP debug trace");
#else
    // AT42QT1011: latch HIGH into the output register BEFORE enabling the
    // driver so the pin never glitches LOW when it becomes an output; then
    // max drive strength and HIGH again for good measure.
    digitalWrite(PIN_TOUCH_PWR, HIGH);
    pinMode(PIN_TOUCH_PWR, OUTPUT);
    gpio_set_drive_capability(GPIO_NUM_2, GPIO_DRIVE_CAP_3);
    digitalWrite(PIN_TOUCH_PWR, HIGH);
    Serial.println("GPIO2 (touch VDD) = HIGH, drive cap 3");

    delay(TOUCH_POWERUP_MS);  // sensor calibration window

    pinMode(PIN_TOUCH_OUT, INPUT);  // plain input: no pull-up/pull-down
    delay(10);                      // short settle
    level = (digitalRead(PIN_TOUCH_OUT) == HIGH);
    Serial.printf("GPIO1 (touch OUT) settled level: %s (expect LOW, no hand)\n",
                  level ? "HIGH" : "LOW");
#endif
    // Seed the debounce state from the settled reading.
    touched      = level;
    lastRawLevel = level;
    rawSinceMs   = lastChangeMs = millis();

    // VBUS: Power_Class::getVBUSVoltage() returns millivolts (int16_t),
    // -1 when the PMIC path cannot report a value.
    int16_t vbusMv = M5.Power.getVBUSVoltage();
    if (vbusMv < 0) {
        Serial.println("VBUS: n/a (PMIC reports no reading)");
    } else {
        Serial.printf("VBUS: %d mV\n", (int)vbusMv);
    }

    uiDrawStatic();  // clear the "hands off" notice, draw final layout
}

// --------------------------------- loop -------------------------------------

void loop()
{
    unsigned long loopUs = micros();
    if (lastLoopUs != 0) {
        unsigned long gap = loopUs - lastLoopUs;
        if (gap > loopMaxUs) loopMaxUs = gap;
        if (gap > LOOP_SLOW_US) loopSlowCount++;
    }
    lastLoopUs = loopUs;
    loopCount++;

    if (ethHardwareOk && serviceUpdate()) return;
    M5.update();
    unsigned long now = millis();

    // ---- touch: always on, Ethernet or not ----
    pollTouch(now);

#if defined(TOUCH_CAP1203)
    // 'd' over serial toggles the CAP debug trace; other chars ignored.
    while (Serial.available()) {
        int c = Serial.read();
        if (c == 'd' || c == 'D') {
            capDebug = !capDebug;
            Serial.printf("CAP debug %s\n", capDebug ? "ON" : "OFF");
        }
    }
#endif

    // RECAL button hit test (wasClicked = finger released inside).
    const auto &t = M5.Touch.getDetail();
    if (t.wasClicked() &&
        t.x >= RECAL_BTN_X && t.x < RECAL_BTN_X + RECAL_BTN_W &&
        t.y >= RECAL_BTN_Y && t.y < RECAL_BTN_Y + RECAL_BTN_H) {
        recalibrate("button");
        now = millis();
    }

    // Release-hold - / + buttons (same wasClicked test as RECAL).
    if (t.wasClicked() &&
        t.x >= REL_MINUS_BTN_X && t.x < REL_MINUS_BTN_X + REL_BTN_W &&
        t.y >= REL_BTN_Y && t.y < REL_BTN_Y + REL_BTN_H) {
        setReleaseHold((long)releaseHoldMs - (long)RELEASE_HOLD_STEP_MS);
    }
    if (t.wasClicked() &&
        t.x >= REL_PLUS_BTN_X && t.x < REL_PLUS_BTN_X + REL_BTN_W &&
        t.y >= REL_BTN_Y && t.y < REL_BTN_Y + REL_BTN_H) {
        setReleaseHold((long)releaseHoldMs + (long)RELEASE_HOLD_STEP_MS);
    }

#if defined(TOUCH_CAP1203)
    // Sensitivity - / + buttons (same wasClicked + rect test; the y band
    // 140..184 doesn't overlap the 188..232 button row).
    if (t.wasClicked() &&
        t.x >= SENS_MINUS_BTN_X && t.x < SENS_MINUS_BTN_X + SENS_BTN_W &&
        t.y >= SENS_BTN_Y && t.y < SENS_BTN_Y + SENS_BTN_H) {
        setCapSensitivity(capSensX - 1);   // -1x (clamped at 1)
    }
    if (t.wasClicked() &&
        t.x >= SENS_PLUS_BTN_X && t.x < SENS_PLUS_BTN_X + SENS_BTN_W &&
        t.y >= SENS_BTN_Y && t.y < SENS_BTN_Y + SENS_BTN_H) {
        setCapSensitivity(capSensX + 1);   // +1x (clamped at 32)
    }
#endif

    // ---- network (gated on W5500 presence only) ----
    if (ethHardwareOk) {
        // DHCP lease maintenance only when the address came from DHCP.
        if (dhcpActive) {
            Ethernet.maintain();
        }

        // State-change sends go out immediately; otherwise repeat the state at
        // OSC_REPEAT_MS, backing off to OSC_REPEAT_FAIL_MS while sends fail
        // (host unreachable) so a dead host can't starve the loop.
        unsigned long repeatMs = lastOscOk ? OSC_REPEAT_MS : OSC_REPEAT_FAIL_MS;
        if (oscSendPending || now - lastOscMs >= repeatMs) {
            oscSendPending = false;
            lastOscMs = now;
            sendOscTouch();
        }

        // Receive: bounded read into a null-terminated buffer.
        int packetSize = udp.parsePacket();
        if (packetSize > 0) {
            IPAddress fromIp   = udp.remoteIP();
            uint16_t  fromPort = udp.remotePort();
            uint8_t packet[256];
            int n = udp.read(packet, sizeof(packet));
            while (udp.available()) udp.read();
            if (n != packetSize || n <= 0) return;
            if (packet[0] == '/' || packet[0] == '#') {
                OscControl command;
                if (!parseOscControl(packet, n, NODE_ID, command)) {
                    Serial.println("OSC control rejected (address/type/range/format)");
                    return;
                }
                snprintf(lastRxText, sizeof(lastRxText), "%s", (const char *)packet);
                if (command.action == OscControl::Recalibrate) recalibrate("osc");
                else if (command.action == OscControl::ReleaseHold) setReleaseHold(command.value);
#if defined(TOUCH_CAP1203)
                else if (command.action == OscControl::Sensitivity) setCapSensitivity(command.value);
#endif
                return;
            }
            size_t textLength = min((size_t)n, sizeof(lastRxText) - 1);
            memcpy(lastRxText, packet, textLength);
            lastRxText[textLength] = '\0';
            Serial.printf("RX from %s:%u: %s\n", fromIp.toString().c_str(),
                          fromPort, lastRxText);
            if (isRecalCommand(lastRxText)) {
                recalibrate("udp");
                now = millis();
            } else {
                unsigned long ms;
                if (parseReleaseCommand(lastRxText, &ms)) {
                    setReleaseHold((long)ms);
                }
#if defined(TOUCH_CAP1203)
                else {
                    int sx;
                    if (parseSensCommand(lastRxText, &sx)) {
                        // only an integer in 1..32 is accepted
                        if (sx >= 1 && sx <= 32) {
                            setCapSensitivity(sx);
                        } else {
                            Serial.printf("sens rejected: %d (need an "
                                          "integer in 1..32)\n", sx);
                        }
                    }
                }
#endif
            }
        }
    } else {
        oscSendPending = false;  // no hardware: nothing can consume the flag
        // Keep complaining on serial every 2 s; never reboot.
        if (now - lastErrMs >= ERROR_PRINT_MS) {
            lastErrMs = now;
            Serial.println("W5500 NOT DETECTED - check seating/pins");
        }
    }

    // ---- UI refresh at >=10 Hz; fields only repaint on change ----
    if (now - lastUiMs >= UI_REFRESH_MS) {
        lastUiMs = now;
        uiRefresh(now);
    }

    // ---- 2 s serial status line (with touch state) ----
    if (now - lastStatusMs >= STATUS_INTERVAL_MS) {
        lastStatusMs = now;
#if defined(TOUCH_CAP1203)
        // Sensor suffix appended to both status lines (CAP build only).
        char sensor[72];
        if (capOk) {
            snprintf(sensor, sizeof(sensor),
                     " Sensor=OK cs3=%d Sens=%dx noise=%lu resets=%lu",
                     capRaw ? 1 : 0, capSensX, (unsigned long)capNoiseCount,
                     (unsigned long)capResets);
        } else {
            snprintf(sensor, sizeof(sensor), " Sensor=MISSING Sens=%dx",
                     capSensX);
        }
#else
        static const char *sensor = "";
#endif
        // Loop timing since the previous status line: loops/s, worst gap,
        // and how many iterations exceeded LOOP_SLOW_US.
        char loopStat[48];
        snprintf(loopStat, sizeof(loopStat), " Loop=%lu/s max=%.1fms slow=%lu",
                 (unsigned long)(loopCount * 1000UL / STATUS_INTERVAL_MS),
                 loopMaxUs / 1000.0f, (unsigned long)loopSlowCount);
        loopCount = loopSlowCount = 0;
#if defined(TOUCH_CAP1203)
        capNoiseCount = 0;
#endif
        loopMaxUs = 0;
        if (ethHardwareOk) {
            char macStr[18];
            formatMac(macStr, sizeof(macStr));
            bool linkOff = (cachedLinkStatus(now) == LinkOFF);
            Serial.printf("MAC=%s IP=%s Link=%s%s Mode=%s Touch=%s TX=%lu OSC=%s%s%s\n",
                          macStr, Ethernet.localIP().toString().c_str(),
                          linkStatusName(linkCache),
                          linkOff ? " (LINK OFF)" : "",
                          dhcpActive ? "DHCP" : "STATIC",
                          touched ? "ON" : "OFF", (unsigned long)txCount,
                          lastOscOk ? "ok" : "FAIL", sensor, loopStat);
        } else {
            Serial.printf("MAC=n/a IP=n/a Link=NO_W5500 Touch=%s TX=%lu%s%s\n",
                          touched ? "ON" : "OFF", (unsigned long)txCount,
                          sensor, loopStat);
        }
    }
}
