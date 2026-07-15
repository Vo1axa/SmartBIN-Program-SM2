#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <Servo.h>
#include <Ticker.h>

// ======================== WiFi & Telegram ========================
const char* WIFI_SSID     = ""; // < Insert your Wi-Fi Adress 
const char* WIFI_PASSWORD = ""; // < Insert your Wi-Fi Password
#define BOT_TOKEN "" // < Insert your Bot ID
#define CHAT_ID   "" // < Insert your User ID

// ======================== Hardware Pins ========================
#define TRIG_PIN_1 D2
#define ECHO_PIN_1 D5
#define TRIG_PIN_2 D6
#define ECHO_PIN_2 D7
#define SERVO_PIN  D1
#define LED_PIN    D0

// ======================== Configuration ========================
#define SERVO_OPEN          180
#define SERVO_CLOSE         0
#define BIN_OPEN_DURATION   3000
#define OPEN_DISTANCE       10
#define FULL_DISTANCE       5
#define FULL_CHECK_DELAY    5000
#define EMPTY_CHECK_DELAY   5000
#define IDLE_CHECK_INTERVAL 120000  // 2 minutes
#define ENTER_TRASH_TIMEOUT 15000   // 15 seconds
#define FULL_SCAN_INTERVAL  5000    // 5 seconds (was 15s — lebih cepat detect)
#define AUTO_RESTART_DELAY  30000   // 30 seconds
#define TELEGRAM_INTERVAL   15000   // 15 seconds

// ======================== State Machine ========================
enum Mode  { MODE_IDLE, MODE_ENTER_TRASH };
enum State { READY, CHECKING_FULL, FULL, CHECKING_EMPTY };

Mode  mode  = MODE_IDLE;
State state = READY;

// ======================== Global Objects ========================
WiFiClientSecure client;
UniversalTelegramBot bot(BOT_TOKEN, client);
Servo binServo;
Ticker telegramTicker;

// ======================== Runtime Variables ========================
unsigned long stateTimer        = 0;
unsigned long modeTimer         = 0;
unsigned long lastIdleCheck     = 0;
unsigned long lastFullScan      = 0;
unsigned long emptyDetectedTime = 0;
int  currentServoPos  = SERVO_CLOSE;
bool servoMoving      = false;
bool telegramNotified = false;
bool waitingForRestart = false;
volatile bool checkTelegram = false;

// ======================== Trash Counter ========================
unsigned int trashCount      = 0;   // total sampah sejak power-on
unsigned int trashSinceEmpty = 0;   // sampah sejak terakhir dikosongkan
bool         lidWasOpen      = false; // deteksi edge: terbuka → tertutup = 1 sampah

// ======================== LED Helper ========================
// Panggil ini setiap kali state berubah supaya LED selalu sinkron
void syncLED() {
  if (state == FULL || state == CHECKING_FULL) {
    digitalWrite(LED_PIN, HIGH);
  } else {
    digitalWrite(LED_PIN, LOW);
  }
}

// ======================== Functions ========================
float getDistance(int trig, int echo) {
  digitalWrite(trig, LOW);
  delayMicroseconds(2);
  digitalWrite(trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(trig, LOW);

  long duration = pulseIn(echo, HIGH, 20000);
  if (duration == 0) return -1;

  float d = duration * 0.034 / 2;
  return (d < 2 || d > 400) ? -1 : d;
}

void moveServo(int target) {
  servoMoving = true;
  int step = (currentServoPos < target) ? 1 : -1;
  for (int pos = currentServoPos; pos != target; pos += step) {
    binServo.write(pos);
    delay(15);
  }
  binServo.write(target);
  currentServoPos = target;
  servoMoving = false;
}

void openBin() {
  Serial.println(">>> Opening bin...");
  lidWasOpen = true;         // tandai tutup sudah terbuka
  moveServo(SERVO_OPEN);
  delay(BIN_OPEN_DURATION);
  moveServo(SERVO_CLOSE);
  Serial.println(">>> Bin closed");

  // Hitung sampah: setiap kali tutup tertutup kembali = 1 item masuk
  if (lidWasOpen) {
    trashCount++;
    trashSinceEmpty++;
    lidWasOpen = false;
    Serial.print("Trash count: ");
    Serial.print(trashCount);
    Serial.print(" | Since last empty: ");
    Serial.println(trashSinceEmpty);
  }

  mode = MODE_ENTER_TRASH;
  modeTimer = millis();
  Serial.println("Mode: ENTER_TRASH (actively monitoring)");
}

void checkFullness() {
  float d = getDistance(TRIG_PIN_2, ECHO_PIN_2);

  switch (state) {
    case READY:
      if (d > 0 && d <= FULL_DISTANCE) {
        state = CHECKING_FULL;
        stateTimer = millis();
        syncLED();
        Serial.println("Checking if bin is full...");
      }
      break;

    case CHECKING_FULL:
      if (d > FULL_DISTANCE || d == -1) {
        state = READY;
        syncLED();
        Serial.println("Bin not full");
        mode = MODE_IDLE;
      } else if (millis() - stateTimer >= FULL_CHECK_DELAY) {
        state = FULL;
        syncLED();                  // <-- LED nyala di sini, langsung
        telegramNotified = false;
        lastFullScan = millis();
        mode = MODE_IDLE;
        Serial.println("\nBIN IS FULL!\nLED: ON\n");
      }
      break;

    case FULL:
      if (d > FULL_DISTANCE || d == -1) {
        state = CHECKING_EMPTY;
        stateTimer = millis();
        Serial.println("Possible empty detected, confirming...");
      }
      break;

    case CHECKING_EMPTY:
      if (d > 0 && d <= FULL_DISTANCE) {
        state = FULL;
        syncLED();
        stateTimer = millis();
      } else if (millis() - stateTimer >= EMPTY_CHECK_DELAY) {
        waitingForRestart = true;
          emptyDetectedTime = millis();
        syncLED();                  // LED mati karena state bukan FULL lagi
        trashSinceEmpty = 0;        // reset counter per-pengosongan
        Serial.println("\nBIN EMPTIED! Waiting 30s before restart...\n");
      }
      break;
  }
}

void restartSystem() {
  state = READY;
  syncLED();
  telegramNotified  = false;
  waitingForRestart = false;
  mode = MODE_IDLE;
  Serial.println("\nSYSTEM RESTARTED!\nBin is ready for use\n");
}

void sendFullNotification() {
  String msg = "⚠️ *BIN IS FULL!* ⚠️\n\n";
  msg += "🗑️ The smart bin needs to be emptied.\n\n";
  msg += "📦 Total sampah masuk: *" + String(trashCount) + "* item\n";
  msg += "📦 Sejak terakhir dikosongkan: *" + String(trashSinceEmpty) + "* item\n";
  msg += "💡 LED: *ON*";
  bot.sendMessage(CHAT_ID, msg, "Markdown");
  Serial.println("Telegram: Full notification sent!");
}

void handleTelegram(int num) {
  for (int i = 0; i < num; i++) {
    String text = bot.messages[i].text;
    String chat = bot.messages[i].chat_id;

    // ── /start ──────────────────────────────────────────────
    if (text == "/start") {
      bot.sendMessage(chat,
        "🗑️ *Smart Bin Bot*\n\n"
        "Available commands:\n"
        "/status  - Check bin status\n"
        "/scan    - Lihat jumlah sampah masuk\n"
        "/restart - Restart system\n"
        "/help    - Show this message",
        "Markdown");
    }

    // ── /status ─────────────────────────────────────────────
    else if (text == "/status") {
      String msg = "🗑️ *Bin Status Report*\n\n";
      if (state == FULL) {
        msg += "Status: ⚠️ *FULL*\n";
        msg += "💡 LED: 🔴 *ON*\n";
        msg += "Action: Please empty the bin!";
      } else if (waitingForRestart) {
        unsigned long remaining = (AUTO_RESTART_DELAY - (millis() - emptyDetectedTime)) / 1000;
        msg += "Status: 🔄 *WAITING FOR RESTART*\n";
        msg += "💡 LED: ⚪ *OFF*\n";
        msg += "Auto-restart in: " + String(remaining) + "s\n";
        msg += "Use /restart to restart now";
      } else {
        msg += "Status: ✅ *READY*\n";
        msg += "💡 LED: ⚪ *OFF*\n";
        msg += "Action: Bin is ready for use";
      }
      bot.sendMessage(chat, msg, "Markdown");
    }

    // ── /scan → Trash Counter ────────────────────────────────
    else if (text == "/scan") {
      String msg = "📊 *Trash Count Report*\n\n";
      msg += "📦 Total sampah masuk (sejak nyala): *" + String(trashCount) + "* item\n";
      msg += "♻️ Sejak terakhir dikosongkan: *" + String(trashSinceEmpty) + "* item\n\n";

      if (state == FULL) {
        msg += "Status tong: ⚠️ *PENUH* — Harap dikosongkan!";
      } else if (waitingForRestart) {
        msg += "Status tong: 🔄 *Menunggu restart*";
      } else {
        msg += "Status tong: ✅ *Normal*";
      }
      bot.sendMessage(chat, msg, "Markdown");
    }

    // ── /restart ─────────────────────────────────────────────
    else if (text == "/restart") {
      if (waitingForRestart || state == FULL) {
        restartSystem();
        bot.sendMessage(chat,
          "✅ *System Restarted!*\n\nThe bin is now ready for use.\n"
          "Counter sampah sejak dikosongkan di-reset ke 0.",
          "Markdown");
      } else {
        bot.sendMessage(chat, "ℹ️ System is already running normally. No restart needed.", "");
      }
    }

    // ── /help ────────────────────────────────────────────────
    else if (text == "/help") {
      bot.sendMessage(chat,
        "🗑️ *Smart Bin Help*\n\n"
        "*Commands:*\n"
        "/start   - Initialize bot\n"
        "/status  - Current bin status\n"
        "/scan    - Lihat jumlah sampah yang sudah masuk\n"
        "/restart - Restart system setelah dikosongkan\n"
        "/help    - Show this message\n\n"
        "*Features:*\n"
        "• Auto full bin detection & LED\n"
        "• Counter sampah masuk (total & per-pengosongan)\n"
        "• 30s auto-restart after emptying\n"
        "• Notifikasi otomatis saat penuh",
        "Markdown");
    }

    // ── Unknown ──────────────────────────────────────────────
    else {
      bot.sendMessage(chat, "Unknown command. Type /help for available commands.", "");
    }
  }
}

void setTelegramFlag() { checkTelegram = true; }

// ======================== Setup ========================
void setup() {
  Serial.begin(115200);
  delay(1000);

  pinMode(TRIG_PIN_1, OUTPUT);
  pinMode(ECHO_PIN_1, INPUT);
  pinMode(TRIG_PIN_2, OUTPUT);
  pinMode(ECHO_PIN_2, INPUT);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(TRIG_PIN_1, LOW);
  digitalWrite(TRIG_PIN_2, LOW);
  digitalWrite(LED_PIN, LOW);

  Serial.println("\n=================================");
  Serial.println("  Smart Bin System Starting");
  Serial.println("=================================");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  client.setInsecure();

  Serial.print("Connecting to WiFi");
  int timeout = 0;
  while (WiFi.status() != WL_CONNECTED && timeout < 40) {
    delay(500);
    Serial.print(".");
    timeout++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi connected! IP: " + WiFi.localIP().toString());
    client.setBufferSizes(512, 512);
    bot.sendMessage(CHAT_ID,
      "🗑️ *Smart Bin Online!*\nStatus: Ready\nType /help for commands.",
      "Markdown");
    telegramTicker.attach(15.0, setTelegramFlag);
  } else {
    Serial.println("\nWiFi failed — running without Telegram.");
  }

  delay(1000);
  binServo.attach(SERVO_PIN);
  delay(500);
  binServo.write(SERVO_CLOSE);
  delay(1000);

  Serial.println("System Ready | Mode: IDLE");
  Serial.println("=================================\n");
  lastIdleCheck = millis();
}

// ======================== Main Loop ========================
void loop() {
  // ===== HIGHEST PRIORITY: SENSOR 1 & SERVO =====
  if (!servoMoving && !waitingForRestart && state != FULL) {
    float proximity = getDistance(TRIG_PIN_1, ECHO_PIN_1);
    if (proximity > 0 && proximity <= OPEN_DISTANCE) {
      openBin();
    }
  }

  // ===== HIGH PRIORITY: FULLNESS CHECK =====
  if (!waitingForRestart) {
    if (mode == MODE_IDLE) {
      if (millis() - lastIdleCheck >= IDLE_CHECK_INTERVAL) {
        lastIdleCheck = millis();
        checkFullness();
      }
    }
    else if (mode == MODE_ENTER_TRASH) {
      checkFullness();
      if (millis() - modeTimer >= ENTER_TRASH_TIMEOUT) {
        mode = MODE_IDLE;
      }
    }

    // Scan lebih sering saat state FULL / CHECKING_EMPTY
    if ((state == FULL || state == CHECKING_EMPTY) &&
        millis() - lastFullScan >= FULL_SCAN_INTERVAL) {
      lastFullScan = millis();
      checkFullness();
    }

    // Kirim notifikasi penuh sekali
    if (state == FULL && !telegramNotified && WiFi.status() == WL_CONNECTED) {
      sendFullNotification();
      telegramNotified = true;
    }
  }

  // ===== AUTO-RESTART =====
  if (waitingForRestart && millis() - emptyDetectedTime >= AUTO_RESTART_DELAY) {
    restartSystem();
    if (WiFi.status() == WL_CONNECTED) {
      bot.sendMessage(CHAT_ID,
        "✅ *System Auto-Restarted*\nBin is ready for use.",
        "Markdown");
    }
  }

  // ===== LOW PRIORITY: TELEGRAM POLLING =====
  if (checkTelegram && WiFi.status() == WL_CONNECTED) {
    checkTelegram = false;
    int num = bot.getUpdates(bot.last_message_received + 1);
    if (num > 0) handleTelegram(num);
  }

  delay(5);
}
