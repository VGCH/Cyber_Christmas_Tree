/*
 * ============================================================================
 * © CYBEREX TECH, 2026 https://habr.com/ru/article/1119656/
 * ============================================================================
 *  CYBER TREE 31 — Прошивка для адресной ёлки
 *  Геометрия: 6 ярусов × 5 светодиодов + 1 звезда = 31 LED (WS2812B)
 *  Платформа: ESP32-C3 SuperMini (Arduino core)
 *  Управление: кнопка + MQTT (Home Assistant) + звук (INMP441)
 * ============================================================================
 *
 *  СХЕМА ПОДКЛЮЧЕНИЯ (по умолчанию):
 *    DATA_PIN  = GPIO1   (лента WS2812B)
 *    BTN_PIN   = GPIO20  (кнопка на GND, внутренняя подтяжка)
 *
 *    INMP441:  VDD -> 3V3, GND -> GND, L/R -> GND (левый канал)
 *              SCK -> GPIO4, WS -> GPIO5, SD -> GPIO6
 *
 *  ПЕРЕД ПРОШИВКОЙ проверь/поправь секцию «КОНФИГУРАЦИЯ ЁЛКИ» ниже:
 *    - направление прокладки ленты (WIRE_BOTTOM_TO_TOP);
 *    - на каком индексе стоит звезда (STAR_LED_INDEX).
 * ============================================================================
 */

#include <FastLED.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <driver/i2s_std.h>   // НОВЫЙ драйвер I2S (IDF 5.x): легаси-версия конфликтует в Arduino core 3.x

// ============================================================
//  СЕТЬ И MQTT
// ============================================================
const char* WIFI_SSID = "ВАША_СЕТЬ_Wi-Fi";
const char* WIFI_PASS = "ВАШ_ПАРОЛЬ_СЕТИ";

// Имя устройства в Wi-Fi роутере (DHCP hostname).
const char* WIFI_HOSTNAME = "Cyber-Tree";

// Интервал между попытками переподключения к Wi-Fi при потере связи, мс
const unsigned long WIFI_RECONNECT_MS = 5000;

const char* MQTT_SERVER = "192.168.0.102";
const int   MQTT_PORT   = 1883;
const char* MQTT_USER   = "mqtt_user";
const char* MQTT_PASS   = "mqtt_pass";

const char* device_id        = "cyber_tree_01";
const char* discovery_prefix = "homeassistant";

// ============================================================
//  КОНФИГУРАЦИЯ ЁЛКИ (ЖЕЛЕЗО)
// ============================================================
#define LEVELS          6      // число ярусов
#define LEDS_PER_LEVEL  5      // светодиодов в одном ярусе
#define TREE_LEDS       (LEVELS * LEDS_PER_LEVEL)   // 30
#define NUM_LEDS        (TREE_LEDS + 1)             // 31 (со звездой)

#define DATA_PIN        1
#define BTN_PIN         20
#define LED_TYPE        WS2812B
#define COLOR_ORDER     GRB

// --- Микрофон INMP441 (I2S) ---
// Подключение: VDD -> 3V3, GND -> GND, L/R -> GND (левый канал)
#define MIC_SCK_PIN     4      // SCK (BCLK) — тактовый сигнал
#define MIC_WS_PIN      5      // WS  (LRCL) — выбор канала
#define MIC_SD_PIN      6      // SD  (DOUT) — данные с микрофона

// Чувствительность VU-метра: уровень = размах_сигнала * MIC_GAIN.
// Слишком вяло реагирует — увеличь, всё время «в потолок» — уменьши.
#define MIC_GAIN        (1.0f / 60000.0f)

// 1 = печатать уровень в Serial раз в 500 мс (помогает подобрать MIC_GAIN), 0 = тихо
#define MIC_DEBUG       1

// Индекс светодиода-звезды в ленте.
//   Если лента проложена снизу-вверх и звезда в конце цепи -> 30
//   Если звезда в начале цепи                               -> 0
#define STAR_LED_INDEX  30

// Направление прокладки ленты на ярусах:
//   true  = первый светодиод внизу ёлки (level 0 = подножие)
//   false = первый светодиод на верхнем ярусе (level 0 = макушка)
#define WIRE_BOTTOM_TO_TOP true

CRGB leds[NUM_LEDS];

// ============================================================
//  СОСТОЯНИЕ СИСТЕМЫ
// ============================================================
enum SystemState { STATE_ON, STATE_SHUTDOWN_ANIM, STATE_OFF };
SystemState sysState = STATE_ON;

uint8_t currentEffect = 0;
const uint8_t NUM_EFFECTS = 19;
uint8_t currentBrightness = 155;

const char* effectNames[] = {
  // --- новые эффекты (заточены под ёлку) ---
  "Радужный поток",   // 0
  "Мерцание звёзд",   // 1
  "Огонь",            // 2
  "Комета",           // 3
  "Аврора",           // 4
  "Рождественский",   // 5
  "Снегопад",         // 6
  "Спираль",          // 7
  "Сияние",           // 8
  "Звезда",           // 9
  // --- перенесённые старые эффекты ---
  "Плазма",           // 10
  "Рябь",             // 11
  "Матрица",          // 12
  "Бегущий огонь",    // 13
  "Молнии",           // 14
  "Цветные вспышки",  // 15
  "Лунная фаза",      // 16
  "Радужный бриз",    // 17
  "VU-метр"           // 18 — звук с INMP441
};

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ==== КНОПКА (с антидребезгом) ====
bool lastRawBtnState = HIGH;       // последнее raw-чтение с пина
bool debouncedBtnState = HIGH;     // отфильтрованное (устоявшееся) состояние
bool lastBtnState = HIGH;          // предыдущее отфильтрованное — для детекта фронтов
unsigned long lastDebounceTime = 0;
const unsigned long DEBOUNCE_MS = 50;     // окно фильтрации дребезга, мс
unsigned long btnPressTime = 0;
bool isLongPress = false;
const unsigned long LONG_PRESS_MS = 1000; // порог длинного нажатия, мс

// ==== ЧАСТИЦЫ / СНЕЖИНКИ ====
#define NUM_SPARKS 24
struct Spark { uint8_t pos; uint8_t hue; uint8_t sat; uint8_t life; };
Spark sparks[NUM_SPARKS];

struct SnowDrop { uint8_t lane; float y; bool active; };
#define NUM_SNOW 10
SnowDrop snow[NUM_SNOW];

// ==== ФЕЙЕРВЕРК (анимация выключения) ====
#define NUM_FIREWORK_PARTICLES 30
struct FireworkParticle { float x, y, dx, dy; uint8_t life; };
FireworkParticle fwParticles[NUM_FIREWORK_PARTICLES];

// ==== МИКРОФОН INMP441 ====
#define MIC_SAMPLE_RATE  16000
#define MIC_BUF_SIZE     256
static int32_t micBuf[MIC_BUF_SIZE];
static i2s_chan_handle_t micChan = NULL;   // хэндл канала нового драйвера I2S
static bool micReady = false;

unsigned long shutdownStartTime = 0;

// ============================================================
//  МАППИНГ КООРДИНАТ -> ИНДЕКС В МАССИВЕ leds[]
//  level: 0 = подножие, LEVELS-1 = верхний ярус
//  pos:   0..LEDS_PER_LEVEL-1 — позиция внутри яруса
// ============================================================
uint16_t treeIndex(uint8_t level, uint8_t pos) {
  if (level >= LEVELS) level = LEVELS - 1;
  if (pos >= LEDS_PER_LEVEL) pos = LEDS_PER_LEVEL - 1;

#if WIRE_BOTTOM_TO_TOP
  // снизу-вверх: level 0 -> первые LEDS_PER_LEVEL индексов
  return (uint16_t)level * LEDS_PER_LEVEL + pos;
#else
  // сверху-вниз: level 0 -> последние LEDS_PER_LEVEL индексов (не считая звезду)
  return (uint16_t)(LEVELS - 1 - level) * LEDS_PER_LEVEL + pos;
#endif
}

uint16_t starIndex() {
  return STAR_LED_INDEX;
}

// ============================================================
//  MQTT (HOME ASSISTANT DISCOVERY)
// ============================================================
void publishDiscovery() {
  String topic = String(discovery_prefix) + "/light/" + device_id + "/config";
  StaticJsonDocument<2048> doc;

  doc["name"] = "Кибер Ёлка";
  doc["uniq_id"] = device_id;
  doc["schema"] = "json";
  doc["cmd_t"]  = String("lamp/") + device_id + "/set";
  doc["stat_t"] = String("lamp/") + device_id + "/state";
  doc["avty_t"] = String("lamp/") + device_id + "/status";
  doc["brightness"] = true;
  doc["brightness_scale"] = 255;
  doc["effect"] = true;

  JsonArray effects = doc.createNestedArray("effect_list");
  for (int i = 0; i < NUM_EFFECTS; i++) effects.add(effectNames[i]);

  JsonObject device = doc.createNestedObject("dev");
  JsonArray ids = device.createNestedArray("ids");
  ids.add(device_id);
  device["name"] = "Кибер Ёлка";
  device["mf"]   = "CYBEREX TECH";
  device["mdl"]  = "Cyber Tree 31";
  device["sw"]   = "2.0";

  String payload;
  serializeJson(doc, payload);
  mqttClient.publish(topic.c_str(), payload.c_str(), true);
}

void sendMqttState() {
  if (!mqttClient.connected()) return;
  String stateTopic = String("lamp/") + device_id + "/state";
  StaticJsonDocument<256> doc;
  doc["state"]      = (sysState == STATE_ON) ? "ON" : "OFF";
  doc["brightness"] = currentBrightness;
  doc["effect"]     = effectNames[currentEffect];
  String payload;
  serializeJson(doc, payload);
  mqttClient.publish(stateTopic.c_str(), payload.c_str());
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<512> doc;
  deserializeJson(doc, payload, length);

  if (doc.containsKey("state")) {
    bool newState = (strcmp(doc["state"], "ON") == 0);
    if (newState && sysState != STATE_ON) {
      sysState = STATE_ON;
      FastLED.clear();
    } else if (!newState && sysState == STATE_ON) {
      startShutdown();
    }
  }

  if (doc.containsKey("brightness")) {
    currentBrightness = doc["brightness"];
    FastLED.setBrightness(currentBrightness);
  }

  if (doc.containsKey("effect")) {
    String eff = doc["effect"];
    for (int i = 0; i < NUM_EFFECTS; i++) {
      if (eff == effectNames[i]) {
        currentEffect = i;
        FastLED.clear();
        initEffect();
        break;
      }
    }
  }
  sendMqttState();
}

// ============================================================
//  ИНИЦИАЛИЗАЦИЯ ЭФФЕКТОВ
// ============================================================
void initSparks() {
  for (int i = 0; i < NUM_SPARKS; i++) sparks[i].life = 0;
}

void initSnow() {
  for (int i = 0; i < NUM_SNOW; i++) snow[i].active = false;
}

void initEffect() {
  initSparks();
  if (currentEffect == 6) initSnow();                                    // Снегопад
  if (currentEffect == 18 && micReady && micChan) {                      // VU-метр: сброс старых данных
    i2s_channel_disable(micChan);   // пересоздание буферов -> свежие сэмплы
    i2s_channel_enable(micChan);
  }
}

// ============================================================
//  АНИМАЦИЯ ВЫКЛЮЧЕНИЯ (ФЕЙЕРВЕРК)
//  Оригинальный эффект из исходной прошивки: частицы разлетаются
//  из центра ёлки, гравитация тянет их к подножию, они гаснут.
//  Координаты: x = позиция в ярусе (0..4), y = уровень (0..5).
// ============================================================
void startShutdown() {
  sysState = STATE_SHUTDOWN_ANIM;
  shutdownStartTime = millis();
  float cx = (LEDS_PER_LEVEL - 1) / 2.0;   // центр по горизонтали
  float cy = (LEVELS - 1) / 2.0;           // центр по вертикали
  for (int i = 0; i < NUM_FIREWORK_PARTICLES; i++) {
    fwParticles[i].x = cx;
    fwParticles[i].y = cy;
    float angle = random(0, 628) / 100.0;          // 0..2π
    float speed = random(10, 45) / 100.0;          // 0.10..0.44
    fwParticles[i].dx = cos(angle) * speed;
    fwParticles[i].dy = sin(angle) * speed;
    fwParticles[i].life = 255;
  }
  sendMqttState();
}

void drawShutdown() {
  fadeToBlackBy(leds, NUM_LEDS, 40);
  for (int i = 0; i < NUM_FIREWORK_PARTICLES; i++) {
    if (fwParticles[i].life > 0) {
      fwParticles[i].x += fwParticles[i].dx;
      fwParticles[i].y += fwParticles[i].dy;
      fwParticles[i].dy -= 0.015;  // гравитация: тянет к подножию (level 0)
      int ix = (int)fwParticles[i].x;   // позиция в ярусе
      int iy = (int)fwParticles[i].y;   // уровень
      if (ix >= 0 && ix < LEDS_PER_LEVEL && iy >= 0 && iy < LEVELS) {
        leds[treeIndex(iy, ix)] = CHSV(0, 255, fwParticles[i].life);  // красный фейерверк
      }
      fwParticles[i].life -= 8;
    }
  }
  // звезда — финальная золотая вспышка (бонус к оригинальному фейерверку)
  if (millis() - shutdownStartTime < 2500) {
    uint8_t starPulse = beatsin8(30, 0, 255);
    leds[starIndex()] = CHSV(45, 180, starPulse);
  }
  if (millis() - shutdownStartTime > 3500) {
    sysState = STATE_OFF;
    FastLED.clear();
  }
}

// ============================================================
//  КНОПКА С АНТИДРЕБЕЗГОМ
//  Алгоритм: считываем raw-сигнал; при любом изменении сбрасываем
//  таймер фильтра. Новое состояние принимаем, только если сигнал
//  продержался неизменным DEBOUNCE_MS (50 мс). Все фронты и логика
//  длинного нажатия работают уже по отфильтрованному состоянию.
// ============================================================
void handleButton() {
  bool reading = digitalRead(BTN_PIN);

  // 1. Антидребезг: при изменении raw-сигнала сбрасываем таймер фильтра
  if (reading != lastRawBtnState) {
    lastRawBtnState = reading;
    lastDebounceTime = millis();
  }

  // 2. Обновляем отфильтрованное состояние, только если сигнал устоялся
  if (debouncedBtnState != lastRawBtnState &&
      (millis() - lastDebounceTime) >= DEBOUNCE_MS) {
    debouncedBtnState = lastRawBtnState;

    // Фронт НАЖАТИЯ (HIGH -> LOW): запоминаем момент нажатия
    if (debouncedBtnState == LOW && lastBtnState == HIGH) {
      btnPressTime = millis();
      isLongPress = false;
    }

    // Фронт ОТПУСКАНИЯ (LOW -> HIGH): короткое нажатие = действие
    if (debouncedBtnState == HIGH && lastBtnState == LOW) {
      if (!isLongPress) {
        if (sysState == STATE_OFF) {
          sysState = STATE_ON;
          FastLED.clear();
          sendMqttState();
        } else if (sysState == STATE_ON) {
          currentEffect = (currentEffect + 1) % NUM_EFFECTS;
          FastLED.clear();
          initEffect();
          sendMqttState();
        }
      }
      isLongPress = false;
    }

    lastBtnState = debouncedBtnState;
  }

  // 3. Длинное нажатие: проверяем по устоявшемуся состоянию
  if (debouncedBtnState == LOW && !isLongPress) {
    if (millis() - btnPressTime > LONG_PRESS_MS) {
      isLongPress = true;
      if (sysState == STATE_ON) startShutdown();
    }
  }
}

// ============================================================
//  ПЕРЕПОДКЛЮЧЕНИЕ К WI-FI
//  Вызывается из loop() при потере связи. Попытка повторяется
//  не чаще WIFI_RECONNECT_MS, чтобы не перегружать радиомодуль.
//  При переподключении имя хоста задаём заново — ESP32 иногда его теряет.
// ============================================================
void reconnectWiFi() {
  static unsigned long lastWifiReconnect = 0;
  if (millis() - lastWifiReconnect < WIFI_RECONNECT_MS) return;
  lastWifiReconnect = millis();

  Serial.println("WiFi lost, reconnecting...");
  WiFi.disconnect();
  delay(50);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(WIFI_HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

// ============================================================
//  SETUP & LOOP
// ============================================================
void setup() {
  Serial.begin(115200);
  pinMode(BTN_PIN, INPUT_PULLUP);
  pinMode(21, OUTPUT);
  digitalWrite(21, HIGH);

  FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setBrightness(currentBrightness);
  FastLED.clear();
  FastLED.show();

  // Wi-Fi: задаём имя хоста ДО begin(), чтобы роутер сразу увидел его в списке клиентов
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(WIFI_HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to WiFi as \"");
  Serial.print(WIFI_HOSTNAME);
  Serial.print("\"...");
  for (int x = 0; x < 160; x++) {
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println(" OK!");
      Serial.print("  IP: ");      Serial.println(WiFi.localIP());
      Serial.print("  Hostname: "); Serial.println(WiFi.getHostname());
      break;
    }
    Serial.print(".");
    delay(100);
  }

  // MQTT
  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(2048);   // 19 эффектов в discovery-payload — нужен запас

  randomSeed(analogRead(0));
  initSparks();
  initSnow();
  micInit();
}

void loop() {
  handleButton();

  // Wi-Fi: переподключение при потере связи
  if (WiFi.status() != WL_CONNECTED) {
    reconnectWiFi();
  }

  // MQTT: поддержание соединения (только если Wi-Fi есть)
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      static unsigned long lastMqttReconnect = 0;
      if (millis() - lastMqttReconnect > 5000) {
        lastMqttReconnect = millis();
        Serial.print("MQTT connect...");
        if (mqttClient.connect(device_id, MQTT_USER, MQTT_PASS,
                               (String("lamp/") + device_id + "/status").c_str(),
                               0, true, "offline")) {
          Serial.println(" OK");
          mqttClient.publish((String("lamp/") + device_id + "/status").c_str(), "online", true);
          publishDiscovery();
          mqttClient.subscribe((String("lamp/") + device_id + "/set").c_str());
          sendMqttState();
        } else {
          Serial.print(" fail rc="); Serial.println(mqttClient.state());
        }
      }
    }
    mqttClient.loop();
  }

  // Рендер ~30 FPS
  static unsigned long lastFrame = 0;
  if (millis() - lastFrame < 33) return;
  lastFrame = millis();

  if (sysState == STATE_ON) {
    switch (currentEffect) {
      case 0: drawRainbowFlow();   break;
      case 1: drawTwinkleStars();  break;
      case 2: drawFire();          break;
      case 3: drawComet();         break;
      case 4: drawAurora();        break;
      case 5: drawChristmas();     break;
      case 6: drawSnowfall();      break;
      case 7: drawSpiral();        break;
      case 8: drawGlow();          break;
      case 9: drawStarBright();    break;
      case 10: drawPlasma();           break;
      case 11: drawRipples();          break;
      case 12: drawMatrixRain();       break;
      case 13: drawRunningFire();      break;
      case 14: drawBlueFlash();        break;
      case 15: drawMultiColorFlashes();break;
      case 16: drawMoonPhase();        break;
      case 17: drawBeachBall();        break;
      case 18: drawVUMeter();         break;
    }
  } else if (sysState == STATE_SHUTDOWN_ANIM) {
    drawShutdown();
  }

  FastLED.show();
}

// ============================================================
//  ЭФФЕКТ 0 — РАДУЖНЫЙ ПОТОК
//  Плавная радуга поднимается снизу вверх, звезда мягко дышит белым.
// ============================================================
void drawRainbowFlow() {
  static uint8_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t hue = t + lvl * 28 + p * 12;
      leds[treeIndex(lvl, p)] = CHSV(hue, 255, 255);
    }
  }
  uint8_t sb = beatsin8(18, 120, 255);
  leds[starIndex()] = CHSV(40, 60, sb);   // тёплый белый
  t += 3;
}

// ============================================================
//  ЭФФЕКТ 1 — МЕРЦАНИЕ ЗВЁЗД
//  Случайные искры, как гирлянда: золото + тёплый белый + редкие цветные.
// ============================================================
void drawTwinkleStars() {
  fadeToBlackBy(leds, NUM_LEDS, 18);

  for (int i = 0; i < NUM_SPARKS; i++) {
    if (sparks[i].life > 0) {
      // life плавно гасит яркость искры
      leds[sparks[i].pos] = CHSV(sparks[i].hue, sparks[i].sat, sparks[i].life);
      sparks[i].life -= 12;
    } else if (random8() < 35) {
      sparks[i].pos = random8(TREE_LEDS);
      uint8_t r = random8();
      if (r < 45)      { sparks[i].hue = 45;  sparks[i].sat = 200; }  // золото
      else if (r < 75) { sparks[i].hue = 0;   sparks[i].sat = 0;   }  // тёплый белый
      else if (r < 90) { sparks[i].hue = 0;   sparks[i].sat = 255; }  // красный
      else             { sparks[i].hue = random8(); sparks[i].sat = 255; }
      sparks[i].life = 255;
    }
  }

  uint8_t sb = beatsin8(12, 100, 255);
  leds[starIndex()] = CHSV(45, 40, sb);
}

// ============================================================
//  ЭФФЕКТ 2 — ОГОНЬ
//  Тёплое пламя от подножия к макушке на основе шума Перлина.
// ============================================================
void drawFire() {
  static uint16_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    // тепло убывает к макушке
    uint8_t baseHeat = 255 - lvl * 28;
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t noise = inoise8(p * 40, lvl * 60, t);
      uint8_t heat  = scale8(baseHeat, noise);
      // горячее -> жёлтый (hue 45), холоднее -> красный (hue 0)
      uint8_t hue = scale8(heat, 45);
      leds[treeIndex(lvl, p)] = CHSV(hue, 255, heat);
    }
  }
  uint8_t sb = beatsin8(22, 80, 255);
  leds[starIndex()] = CHSV(35, 150, sb);    // тёплая звезда
  t += 4;
}

// ============================================================
//  ЭФФЕКТ 3 — КОМЕТА
//  Яркая точка с хвостом бежит по всем светодиодам ёлки, включая звезду.
// ============================================================
void drawComet() {
  static uint8_t head = 0;
  static uint8_t hue  = 0;
  fadeToBlackBy(leds, NUM_LEDS, 60);

  leds[head] = CHSV(hue, 255, 255);
  for (int k = 1; k <= 6; k++) {
    uint8_t tp = (head + NUM_LEDS - k) % NUM_LEDS;
    uint8_t v  = 255 - k * 36;
    leds[tp] |= CHSV(hue, 255, v);
  }

  head = (head + 1) % NUM_LEDS;
  if (head == 0) hue += 28;
}

// ============================================================
//  ЭФФЕКТ 4 — АВРОРА
//  Плавные волны зелёно-бирюзово-фиолетовых оттенков, как северное сияние.
// ============================================================
void drawAurora() {
  static uint16_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t v = (sin8(p * 22 + t) + sin8(lvl * 28 + t / 2)) / 2;
      uint8_t hue = 120 + (sin8(lvl * 18 + t / 3) / 5);  // 120..171: зелёный -> бирюза
      leds[treeIndex(lvl, p)] = CHSV(hue, 255, v);
    }
  }
  leds[starIndex()] = CHSV(180, 120, beatsin8(14, 70, 255));
  t += 2;
}

// ============================================================
//  ЭФФЕКТ 5 — РОЖДЕСТВЕНСКИЙ
//  Классическое чередование красный / зелёный / золотой, медленно бегущее.
// ============================================================
void drawChristmas() {
  static uint8_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t phase = (t + lvl * 5 + p * 2) % 30;
      CRGB c;
      if (phase < 10)      c = CRGB(220, 0, 0);    // красный
      else if (phase < 20) c = CRGB(0, 160, 0);    // зелёный
      else                 c = CRGB(255, 200, 0);  // золотой
      leds[treeIndex(lvl, p)] = c;
    }
  }
  uint8_t sb = beatsin8(20, 150, 255);
  leds[starIndex()] = CHSV(45, 200, sb);
  t += 1;
}

// ============================================================
//  ЭФФЕКТ 6 — СНЕГОПАД
//  Белые капли падают сверху вниз по случайным «дорожкам» (позициям яруса).
// ============================================================
void drawSnowfall() {
  fadeToBlackBy(leds, NUM_LEDS, 45);

  // спавн новых снежинок сверху
  if (random8() < 80) {
    for (int i = 0; i < NUM_SNOW; i++) {
      if (!snow[i].active) {
        snow[i].lane   = random8(LEDS_PER_LEVEL);
        snow[i].y      = (float)(LEVELS - 1) + 0.5;  // чуть выше верхнего яруса
        snow[i].active = true;
        break;
      }
    }
  }

  for (int i = 0; i < NUM_SNOW; i++) {
    if (!snow[i].active) continue;
    int iy = (int)snow[i].y;
    if (iy >= 0 && iy < LEVELS) {
      // яркость зависит от высоты: у подножия чуть тусклее
      uint8_t b = 200 + (iy * 10);
      leds[treeIndex(iy, snow[i].lane)] = CHSV(0, 0, b);
    }
    snow[i].y -= 0.3;
    if (snow[i].y < -1) snow[i].active = false;
  }

  // холодная белая звезда
  uint8_t sb = beatsin8(18, 100, 255);
  leds[starIndex()] = CHSV(200, 40, sb);
}

// ============================================================
//  ЭФФЕКТ 7 — СПИРАЛЬ
//  Светящаяся точка с хвостом бежит по спирали снизу вверх, потом звезда.
// ============================================================
void drawSpiral() {
  static uint8_t t = 0;
  fadeToBlackBy(leds, NUM_LEDS, 70);

  // голова спирали проходит по всем 30 LED дерева, затем прыгает на звезду
  int head = (t / 3) % (TREE_LEDS + 1);
  for (int k = 0; k < 9; k++) {
    int idx = head - k;
    if (idx < 0) idx += (TREE_LEDS + 1);
    uint8_t lvl = idx / LEDS_PER_LEVEL;
    uint8_t pos = idx % LEDS_PER_LEVEL;
    uint8_t v   = 255 - k * 26;
    if (idx < TREE_LEDS) {
      leds[treeIndex(lvl, pos)] |= CHSV(t + k * 10, 255, v);
    } else {
      // попадание на звезду
      leds[starIndex()] = CHSV(45, 180, v);
    }
  }
  t += 3;
}

// ============================================================
//  ЭФФЕКТ 8 — СИЯНИЕ
//  Мягкое «дыхание» всей ёлки с медленным сдвигом цвета, звезда дышит золотом.
// ============================================================
void drawGlow() {
  static uint16_t t = 0;
  uint8_t breathe = beatsin8(14, 50, 255);
  uint8_t baseHue = t / 4;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      leds[treeIndex(lvl, p)] = CHSV(baseHue + lvl * 8, 210, breathe);
    }
  }
  leds[starIndex()] = CHSV(45, 110, beatsin8(18, 90, 255));
  t += 1;
}

// ============================================================
//  ЭФФЕКТ 9 — ЗВЕЗДА
//  Дерево тихо переливается тёплым золотом, звезда — главный герой:
//  ярко пульсирует и иногда вспыхивает белым.
// ============================================================
void drawStarBright() {
  static uint16_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t hue = 42 + (sin8(lvl * 22 + t) / 10);   // 42..67: золото -> янтарь
      uint8_t v   = 35 + (sin8(p * 28 + t / 2) / 6);  // лёгкое мерцание
      leds[treeIndex(lvl, p)] = CHSV(hue, 160, v);
    }
  }
  uint8_t pulse = beatsin8(22, 170, 255);
  if (random8() < 12) {
    // редкая яркая белая вспышка
    leds[starIndex()] = CHSV(45, 0, 255);
  } else {
    leds[starIndex()] = CHSV(45, 110, pulse);
  }
  t += 2;
}

// ============================================================
//                     СТАРЫЕ ЭФФЕКТЫ
//   перенесены из оригинальной матричной прошивки и адаптированы
//   под геометрию ёлки (6 ярусов × 5 LED + звезда).
// ============================================================

// ============================================================
//  ЭФФЕКТ 10 — ПЛАЗМА
//  Классическая плазма на трёх синусоидах, hue определяется значением.
// ============================================================
void drawPlasma() {
  static uint16_t t = 0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      uint8_t v = sin8(p * 15 + t) + sin8(lvl * 20 + t) + sin8((p + lvl) * 10 + t);
      leds[treeIndex(lvl, p)] = CHSV(v, 255, 255);
    }
  }
  leds[starIndex()] = CHSV(t, 255, 255);
  t += 2;
}

// ============================================================
//  ЭФФЕКТ 11 — РЯБЬ
//  Концентрические круги от центра ёлки, синий оттенок.
// ============================================================
void drawRipples() {
  static uint16_t t = 0;
  float cx = (LEDS_PER_LEVEL - 1) / 2.0;
  float cy = (LEVELS - 1) / 2.0;
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      float dist = sqrt(pow(p - cx, 2) + pow(lvl - cy, 2));
      uint8_t v = sin8(dist * 40 - t * 3);
      leds[treeIndex(lvl, p)] = CHSV(160, 255, v);
    }
  }
  leds[starIndex()] = CHSV(160, 255, beatsin8(20, 100, 255));
  t += 2;
}

// ============================================================
//  ЭФФЕКТ 12 — МАТРИЦА
//  Зелёные «капли» падают сверху вниз по каждой из 5 дорожек.
// ============================================================
void drawMatrixRain() {
  static int8_t drops[LEDS_PER_LEVEL];
  static bool init = false;
  if (!init) {
    for (uint8_t i = 0; i < LEDS_PER_LEVEL; i++) drops[i] = random8(LEVELS);
    init = true;
  }
  fadeToBlackBy(leds, NUM_LEDS, 30);
  for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
    if (drops[p] >= 0 && drops[p] < LEVELS) {
      // яркая зелёная голова
      leds[treeIndex(drops[p], p)] = CRGB(150, 255, 255);
      // хвост над головой
      if (drops[p] < LEVELS - 1) leds[treeIndex(drops[p] + 1, p)] = CRGB(0, 100, 255);
    }
    if (random8() < 40) {
      drops[p]--;
      if (drops[p] < -3) drops[p] = LEVELS - 1 + random8(0, 3);
    }
  }
  leds[starIndex()] = CHSV(100, 255, beatsin8(20, 50, 200));
}

// ============================================================
//  ЭФФЕКТ 13 — БЕГУЩИЙ ОГОНЬ
//  Точка с цветным ореолом хаотично скачет по ёлке.
// ============================================================
void drawRunningFire() {
  static float fx = 2.0, fy = 0.0, dx = 0.3, dy = 0.4;
  static uint8_t hue = 10;
  fadeToBlackBy(leds, NUM_LEDS, 50);
  fx += dx; fy += dy;
  if (fx <= 0 || fx >= LEDS_PER_LEVEL - 1) { dx = -dx; fx = constrain(fx, 0, LEDS_PER_LEVEL - 1); }
  if (fy <= 0 || fy >= LEVELS - 1)         { dy = -dy; fy = constrain(fy, 0, LEVELS - 1); }
  if (random8() < 10) {
    dx += (random8(2) == 0) ? 0.1 : -0.1;
    dy += (random8(2) == 0) ? 0.1 : -0.1;
    dx = constrain(dx, -0.6, 0.6);
    dy = constrain(dy, -0.6, 0.6);
  }
  int ix = (int)fx; int iy = (int)fy;
  leds[treeIndex(iy, ix)] = CHSV(hue, 255, 255);
  if (ix > 0)                  leds[treeIndex(iy, ix - 1)] = CHSV(hue, 255, 100);
  if (ix < LEDS_PER_LEVEL - 1) leds[treeIndex(iy, ix + 1)] = CHSV(hue, 255, 100);
  if (iy > 0)                  leds[treeIndex(iy - 1, ix)] = CHSV(hue, 255, 100);
  if (iy < LEVELS - 1)         leds[treeIndex(iy + 1, ix)] = CHSV(hue, 255, 100);
  hue += 1;
  // звезда тёплая, мерцает
  leds[starIndex()] = CHSV(hue / 2, 200, beatsin8(20, 80, 255));
}

// ============================================================
//  ЭФФЕКТ 14 — МОЛНИИ
//  Случайные синие вспышки по ёлке, звезда изредка вспыхивает белым.
// ============================================================
void drawBlueFlash() {
  fadeToBlackBy(leds, NUM_LEDS, 25);
  if (random8() < 15) {
    uint8_t rp = random8(LEDS_PER_LEVEL);
    uint8_t rl = random8(LEVELS);
    leds[treeIndex(rl, rp)]  = CRGB::Blue;
    leds[treeIndex(rl, rp)] += CRGB(0, 0, 100);
  }
  if (random8() < 5) {
    leds[starIndex()] = CRGB::White;
  } else {
    leds[starIndex()] = CHSV(160, 200, beatsin8(15, 50, 150));
  }
}

// ============================================================
//  ЭФФЕКТ 15 — ЦВЕТНЫЕ ВСПЫШКИ
//  Яркие искры случайных цветов загораются и плавно гаснут.
// ============================================================
void drawMultiColorFlashes() {
  static uint8_t starHue = 0;
  fadeToBlackBy(leds, NUM_LEDS, 20);
  for (int i = 0; i < NUM_SPARKS; i++) {
    if (sparks[i].life > 0) {
      leds[sparks[i].pos] = CHSV(sparks[i].hue, 255, sparks[i].life);
      sparks[i].life -= 15;
    } else if (random8() < 15) {
      sparks[i].pos  = random8(TREE_LEDS);
      sparks[i].hue  = random8();
      sparks[i].sat  = 255;
      sparks[i].life = 255;
    }
  }
  leds[starIndex()] = CHSV(starHue, 255, beatsin8(20, 100, 255));
  starHue += 1;
}

// ============================================================
//  ЭФФЕКТ 16 — ЛУННАЯ ФАЗА
//  Ёлка как подсвеченная сфера: свет «обходит» её по фазе, как луна.
// ============================================================
void drawMoonPhase() {
  static uint16_t phase = 0;
  float angle = (phase / 510.0) * 2.0 * PI + PI;
  float Lx = -sin(angle);
  float Lz = cos(angle);
  CRGB moonColor = CRGB(180, 200, 255);
  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    float dy = (lvl - (LEVELS - 1) / 2.0) / ((LEVELS - 1) / 2.0);
    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      float dx = (p - (LEDS_PER_LEVEL - 1) / 2.0) / ((LEDS_PER_LEVEL - 1) / 2.0);
      float dz2 = 1.0 - dx * dx - dy * dy;
      if (dz2 <= 0) {
        leds[treeIndex(lvl, p)] = CRGB::Black;
      } else {
        float dz = sqrt(dz2);
        float intensity = (dx * Lx + dz * Lz);
        uint8_t noise = inoise8(p * 60, lvl * 60, 0);
        intensity *= (0.85 + (noise / 255.0) * 0.3);
        if (intensity > 0.0) {
          uint8_t b = (uint8_t)(intensity * 255.0 * 1.3);
          if (b > 255) b = 255;
          if (sqrt(dx * dx + dy * dy) > 0.85) b = scale8(b, 180);
          leds[treeIndex(lvl, p)] = moonColor;
          leds[treeIndex(lvl, p)].nscale8_video(b);
        } else {
          leds[treeIndex(lvl, p)] = CRGB::Black;
        }
      }
    }
  }
  leds[starIndex()] = CRGB(220, 230, 255);  // звезда — яркая лунно-белая
  phase++;
  if (phase > 510) phase = 0;
}

// ============================================================
//  ЭФФЕКТ 17 — РАДУЖНЫЙ БРИЗ
//  Радужная сфера с затенением по краям, секции цветов вращаются.
// ============================================================
void drawBeachBall() {
  static uint8_t t = 0;
  for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
    int section = p / 2;   // 5 LED -> секции 0,0,1,1,2
    uint8_t hue = t + (section * 64);
    float dx = (p - (LEDS_PER_LEVEL - 1) / 2.0) / ((LEDS_PER_LEVEL - 1) / 2.0);
    float h_shade = sqrt(1.0 - dx * dx);
    if (h_shade < 0.2) h_shade = 0.2;
    for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
      float dy = (lvl - (LEVELS - 1) / 2.0) / ((LEVELS - 1) / 2.0);
      float v_shade = sqrt(1.0 - dy * dy);
      if (v_shade < 0.2) v_shade = 0.2;
      uint8_t brightness = (uint8_t)(255 * h_shade * v_shade);
      leds[treeIndex(lvl, p)] = CHSV(hue, 255, brightness);
    }
  }
  leds[starIndex()] = CHSV(t, 255, 255);
  t += 1;
}

// ============================================================
//  МИКРОФОН INMP441 (I2S, новый драйвер esp-idf 5.x)
//  ВАЖНО: используется НОВЫЙ API (driver/i2s_std.h), т.к. старый
//  (driver/i2s.h) в Arduino core 3.x конфликтует с системным
//  драйвером и выдаёт ошибку "CONFLICT! The new i2s driver...".
//
//  Микрофон отдаёт 24-битные отсчёты в 32-битном фрейме I2S.
//  Уровень считаем по размаху сигнала (max-min) — это автоматически
//  убирает постоянную составляющую и хорошо работает для VU-метра.
// ============================================================
void micInit() {
  // 1. Выделяем канал: I2S0, ведущий, только приём (микрофон)
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  if (i2s_new_channel(&chanCfg, NULL, &micChan) != ESP_OK) {
    Serial.println("INMP441: i2s_new_channel FAILED (I2S0 занят?)");
    micChan = NULL;
    return;
  }

  // 2. Конфигурация стандартного режима: Philips, 32 бита, моно
  i2s_std_config_t stdCfg = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)MIC_SCK_PIN,
      .ws   = (gpio_num_t)MIC_WS_PIN,
      .dout = I2S_GPIO_UNUSED,
      .din  = (gpio_num_t)MIC_SD_PIN,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false }
    }
  };
  // L/R на GND = микрофон отдаёт данные в левом слоте
  stdCfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

  // 3. Инициализация и запуск
  if (i2s_channel_init_std_mode(micChan, &stdCfg) != ESP_OK) {
    Serial.println("INMP441: i2s_channel_init FAILED");
    i2s_del_channel(micChan);
    micChan = NULL;
    return;
  }
  if (i2s_channel_enable(micChan) != ESP_OK) {
    Serial.println("INMP441: i2s_channel_enable FAILED");
    i2s_del_channel(micChan);
    micChan = NULL;
    return;
  }
  micReady = true;
  Serial.println("INMP441: ready (new i2s driver)");
}

// Возвращает уровень громкости 0..1 или -1, если данных нет.
float readMicLevel() {
  if (!micReady || !micChan) return -1.0f;

  size_t bytesRead = 0;
  esp_err_t err = i2s_channel_read(micChan, micBuf, sizeof(micBuf),
                                   &bytesRead, 30);   // таймаут в мс (не в тиках!)
  if (err != ESP_OK || bytesRead < sizeof(int32_t)) return -1.0f;

  int samples = bytesRead / sizeof(int32_t);
  int32_t minV = INT32_MAX, maxV = INT32_MIN;
  for (int i = 0; i < samples; i++) {
    int32_t v = micBuf[i] >> 8;          // 24-битный отсчёт
    if (v < minV) minV = v;
    if (v > maxV) maxV = v;
  }

  int32_t pp = maxV - minV;              // размах сигнала
  float level = (float)pp * MIC_GAIN;
  if (level > 1.0f) level = 1.0f;
  return level;
}

// ============================================================
//  ЭФФЕКТ 18 — VU-МЕТР (звук с INMP441)
//  Громкость заполняет ёлку снизу вверх: зелёный -> жёлтый -> красный.
//  Яркая точка — пик с медленным спадом. Звезда — индикатор максимума.
// ============================================================
void drawVUMeter() {
  static float vuLevel = 0;                  // сглаженный уровень
  static float vuPeak  = 0;                  // пик
  static unsigned long peakTime = 0;

  // 1. Читаем громкость: быстрая атака, плавный спад
  float raw = readMicLevel();
  if (raw >= 0) {
    if (raw > vuLevel) vuLevel = raw;
    else vuLevel += (raw - vuLevel) * 0.10f;
  } else {
    vuLevel *= 0.92f;                        // данных нет — плавно гаснем
  }
  if (vuLevel < 0.001f) vuLevel = 0;

  // 2. Держим пик 600 мс, потом медленно опускаем
  if (vuLevel >= vuPeak) { vuPeak = vuLevel; peakTime = millis(); }
  else if (millis() - peakTime > 600) vuPeak *= 0.965f;

  // 3. Столбик: частично заполненный ярус светится частично
  float litF = vuLevel * LEVELS;
  uint8_t peakLvl = (uint8_t)(vuPeak * LEVELS);
  if (peakLvl >= LEVELS) peakLvl = LEVELS - 1;

  for (uint8_t lvl = 0; lvl < LEVELS; lvl++) {
    uint8_t hue = 96 - lvl * 16;             // 96 зелёный -> 16 красный
    uint8_t litInLevel = 0;
    if ((float)lvl < litF) {
      float frac = litF - lvl;
      litInLevel = (frac >= 1.0f) ? LEDS_PER_LEVEL
                                  : (uint8_t)(frac * LEDS_PER_LEVEL + 0.5f);
    }
    bool peakHere = (lvl == peakLvl) && (vuPeak > 0.03f) &&
                    (litInLevel < LEDS_PER_LEVEL);

    for (uint8_t p = 0; p < LEDS_PER_LEVEL; p++) {
      if (p < litInLevel)  leds[treeIndex(lvl, p)] = CHSV(hue, 255, 255);
      else if (peakHere)   leds[treeIndex(lvl, p)] = CHSV(hue, 220, 90);
      else                 leds[treeIndex(lvl, p)] = CRGB::Black;
    }
  }

  // 4. Звезда: тёплая в тишине, оранжевая и красная на громких звуках
  if (vuLevel > 0.80f)      leds[starIndex()] = CHSV(0, 255, 255);
  else if (vuLevel > 0.55f) leds[starIndex()] = CHSV(32, 255, 255);
  else                      leds[starIndex()] = CHSV(45, 180, beatsin8(30, 100, 255));

  // 5. Отладка: уровень в Serial раз в 500 мс (для подбора MIC_GAIN)
#if MIC_DEBUG
  static unsigned long lastDbg = 0;
  if (millis() - lastDbg > 500) {
    lastDbg = millis();
    Serial.printf("VU: %.2f  peak: %.2f\n", vuLevel, vuPeak);
  }
#endif
}
