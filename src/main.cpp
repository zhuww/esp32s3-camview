// ESP32-S3 屏板 —— ESP32-CAM 远程视频播放器（ILI9488 18-bit + FT6336）
#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <JPEGDEC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <driver/spi_master.h>
#include "secrets.h"

// 屏幕引脚（屏模块丝印实测）
#define TFT_CS 10
#define TFT_DC 17
#define TFT_RST 18
#define TFT_BL 16
#define TFT_MOSI 11
#define TFT_MISO 13
#define TFT_SCK 12
#define TOUCH_SDA 6
#define TOUCH_SCL 7
#define TOUCH_ADDR 0x38   // FT6336

#define W 480
#define H 320

// MQTT / UDP
const char* MQTT_HOST = "192.168.1.133";
const int   MQTT_PORT = 1883;
const char* DEVICE_ID = "esp32s3-screen";
const int   SCREEN_UDP_PORT = 9451;

// 帧缓冲（前置声明，供 tftFill / scale / push 使用）
const int DEC_W = 320, DEC_H = 240;
const int FB_W = 480, FB_H = 320;
uint16_t* dec = nullptr;      // 320x240 RGB565 缓冲（PSRAM，JPEG 解码输出 / 裸数据直接拷贝）
uint8_t*  rgb666 = nullptr;   // 480x320x3 RGB666 显示缓冲（18-bit 色，直接 SPI 推）

// ============ ILI9481/ILI9488 18-bit 驱动（IDF SPI + DMA） ============
static spi_device_handle_t spiHandle = nullptr;

static void spiTx(const uint8_t* buf, size_t len) {
  const size_t MAX_CHUNK = 32000;   // S3 SPI 单次 DMA 上限 32768 字节，留余量
  while (len > 0) {
    size_t n = (len > MAX_CHUNK) ? MAX_CHUNK : len;
    spi_transaction_t t = {};
    t.length = n * 8;
    t.tx_buffer = buf;
    spi_device_transmit(spiHandle, &t);
    buf += n;
    len -= n;
  }
}

static void cmd(uint8_t c) { digitalWrite(TFT_DC, LOW);  spiTx(&c, 1); }
static void data(uint8_t d) { digitalWrite(TFT_DC, HIGH); spiTx(&d, 1); }
static void data16(uint16_t v) { uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)(v & 0xFF)}; digitalWrite(TFT_DC, HIGH); spiTx(b, 2); }
static void beginW() { digitalWrite(TFT_CS, LOW); }
static void endW()   { digitalWrite(TFT_CS, HIGH); }

static void tftReset() {
  digitalWrite(TFT_RST, HIGH); delay(10);
  digitalWrite(TFT_RST, LOW);  delay(10);
  digitalWrite(TFT_RST, HIGH); delay(150);
}

static void tftInit() {
  tftReset();
  beginW();
  cmd(0x01); delay(5);        // SWRESET（软件复位）
  cmd(0x11); delay(120);      // SLPOUT（退出睡眠，须在 COLMOD 之前）
  cmd(0x3A); data(0x66);      // COLMOD 18-bit（RGB666，此屏 565 模式硬件不支持）
  cmd(0x36); data(0x28);      // MADCTL 横屏（MV|BGR）
  cmd(0xE0); // gamma+
  data(0x00); data(0x03); data(0x09); data(0x08); data(0x16); data(0x0A); data(0x3F); data(0x78);
  data(0x4C); data(0x09); data(0x0A); data(0x08); data(0x16); data(0x1A); data(0x0F);
  cmd(0xE1); // gamma-
  data(0x00); data(0x16); data(0x19); data(0x03); data(0x0F); data(0x05); data(0x32); data(0x45);
  data(0x46); data(0x04); data(0x0E); data(0x0D); data(0x35); data(0x37); data(0x0F);
  cmd(0xC0); data(0x17); data(0x15);
  cmd(0xC1); data(0x41);
  cmd(0xC5); data(0x00); data(0x12); data(0x80);
  cmd(0xB0); data(0x00);
  cmd(0xB1); data(0xA0);
  cmd(0xB4); data(0x02);
  cmd(0xB6); data(0x02); data(0x02); data(0x3B);
  cmd(0xB7); data(0xC6);
  cmd(0xF7); data(0xA9); data(0x51); data(0x2C); data(0x82);
  cmd(0x29); delay(25);       // DISPON
  endW();
}

static void tftSetWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
  beginW();
  cmd(0x2A); data16(x0); data16(x1);
  cmd(0x2B); data16(y0); data16(y1);
  cmd(0x2C);
  digitalWrite(TFT_DC, HIGH);
}

static void tftFill(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint8_t r, uint8_t g, uint8_t b) {
  tftSetWindow(x0, y0, x1, y1);
  uint32_t n = (uint32_t)(x1 - x0 + 1) * (y1 - y0 + 1);
  uint8_t* p = rgb666;
  for (uint32_t i = 0; i < n; i++) { *p++ = r; *p++ = g; *p++ = b; }
  spiTx(rgb666, n * 3);   // 复用 rgb666 缓冲，DMA 一次推
  endW();
}

uint32_t lastFps = 0, fpsN = 0;   // 帧率统计（showFrame 里自增）

// ============ JPEG 解码 ============
JPEGDEC jpeg;

int jpegDraw(JPEGDRAW* pDraw) {
  uint16_t* dst = dec + (uint32_t)pDraw->y * DEC_W + pDraw->x;
  const uint16_t* src = pDraw->pPixels;
  for (int row = 0; row < pDraw->iHeight; row++)
    memcpy(dst + (uint32_t)row * DEC_W, src + (uint32_t)row * pDraw->iWidth, pDraw->iWidth * 2);
  return 1;
}

// 320x240 -> 480x320 最近邻放大，同时 RGB565 -> RGB666（3 字节/像素），直接填 rgb666
// 用增量定点（累加器）替代每像素的乘法/除法
void scaleToRgb666() {
  uint8_t* d = rgb666;
  int sy = 0, vacc = 0;
  for (int ty = 0; ty < FB_H; ty++) {
    const uint16_t* s = dec + (uint32_t)sy * DEC_W;
    int sx = 0, acc = 0;
    for (int tx = 0; tx < FB_W; tx++) {
      uint16_t p = s[sx];
      uint8_t r5 = (p >> 11) & 0x1F, g6 = (p >> 5) & 0x3F, b5 = p & 0x1F;
      uint8_t r6 = (r5 << 1) | (r5 >> 4), b6 = (b5 << 1) | (b5 >> 4);
      *d++ = r6 << 2; *d++ = g6 << 2; *d++ = b6 << 2;
      acc += DEC_W; if (acc >= FB_W) { acc -= FB_W; sx++; }
    }
    vacc += DEC_H; if (vacc >= FB_H) { vacc -= FB_H; sy++; }
  }
}

// 整屏批量推：DMA 一次传输整个帧缓冲（460KB @ 40MHz）
void pushRgb666() {
  tftSetWindow(0, 0, FB_W - 1, FB_H - 1);   // 写 0x2A/0x2B/0x2C，DC 已置 HIGH
  spiTx(rgb666, FB_W * FB_H * 3);            // DMA 推整个帧
  endW();
}

void showFrame(uint8_t* data, uint32_t len) {
  static bool bgCleared = false;
  uint32_t t0 = millis();
  if (!bgCleared) { tftFill(0, 0, W - 1, H - 1, 0, 0, 0); bgCleared = true; }  // 清掉开机红屏
  if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) {
    // JPEG：软件解码到 dec（320x240 RGB565）
    memset(dec, 0, DEC_W * DEC_H * 2);
    if (jpeg.openRAM(data, len, jpegDraw)) {
      jpeg.setPixelType(RGB565_LITTLE_ENDIAN);   // ESP32 小端 CPU 直接按 uint16_t 读，须小端
      int scale = (jpeg.getWidth() > DEC_W) ? JPEG_SCALE_HALF : 0;
      jpeg.decode(0, 0, scale);
      jpeg.close();
    }
  } else {
    // 裸 RGB565（320x240）：直接拷贝进 dec，免 JPEG 解码
    memcpy(dec, data, min(len, (uint32_t)(DEC_W * DEC_H * 2)));
  }
  uint32_t t1 = millis();
  scaleToRgb666();
  uint32_t t2 = millis();
  pushRgb666();
  uint32_t t3 = millis();
  fpsN++;
  static uint32_t cnt = 0;
  if (++cnt % 20 == 0)
    Serial.printf("[timing] 解=%u 缩=%u 推=%u 总=%u ms\n", t1 - t0, t2 - t1, t3 - t2, t3 - t0);
}

// ============ UDP 接收（双核：core0 收包任务 + core1 显示） ============
int udpSock = -1;
#define MAX_FRAME (256u * 1024u)
uint8_t* recvBuf = nullptr;   // 重组缓冲（收包任务专用）
uint8_t* showBuf = nullptr;   // 最新完整帧 JPEG（收包写 / 显示读）
uint8_t* dispBuf = nullptr;   // 显示任务私有副本（解码期间不被收包覆盖）
uint32_t showLen = 0;
volatile bool frameReady = false;
SemaphoreHandle_t frameMutex = nullptr;

// 收包任务（core0）：持续阻塞收 UDP，重组，维护"最新完整帧"
void udpTask(void* arg) {
  uint8_t pkt[1400];
  uint32_t rxFid = 0, rxLen = 0, rxGot = 0;
  uint16_t rxTotal = 0; bool rxActive = false;
  while (true) {
    int n = lwip_recvfrom(udpSock, pkt, sizeof(pkt), 0, NULL, NULL);  // 阻塞收一包
    if (n < 24) continue;
    if (pkt[0] != 0x45 || pkt[1] != 0x56 || pkt[2] != 1) continue;
    uint32_t fid = pkt[3] | (pkt[4]<<8) | (pkt[5]<<16) | ((uint32_t)pkt[6]<<24);
    uint16_t frag = pkt[7] | (pkt[8]<<8), total = pkt[9] | (pkt[10]<<8);
    uint32_t flen = pkt[11] | (pkt[12]<<8) | (pkt[13]<<16) | ((uint32_t)pkt[14]<<24);
    if (total == 0 || total > 512 || flen == 0 || flen > MAX_FRAME || frag >= total) continue;
    if (!rxActive || fid != rxFid) { rxActive = true; rxFid = fid; rxTotal = total; rxLen = flen; rxGot = 0; }
    size_t off = (size_t)frag * 1376;
    size_t payLen = min((size_t)1376, flen - off);
    memcpy(recvBuf + off, pkt + 24, payLen);
    rxGot += payLen;
    if (rxGot >= rxLen) {
      rxActive = false; rxGot = 0;
      xSemaphoreTake(frameMutex, portMAX_DELAY);
      memcpy(showBuf, recvBuf, rxLen);   // 覆盖旧帧，始终只留最新
      showLen = rxLen;
      frameReady = true;
      xSemaphoreGive(frameMutex);
    }
  }
}

void udpInit() {
  udpSock = lwip_socket(AF_INET, SOCK_DGRAM, 0);
  int rcvbuf = 64 * 1024;   // 大接收缓冲，避免显示期间收包丢帧
  lwip_setsockopt(udpSock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(SCREEN_UDP_PORT);
  addr.sin_addr.s_addr = INADDR_ANY;
  lwip_bind(udpSock, (struct sockaddr*)&addr, sizeof(addr));
}

// ============ FT6336 触摸 ============
bool touchRead(int* x, int* y) {
  Wire.beginTransmission(TOUCH_ADDR); Wire.write(0x01); Wire.endTransmission(false);
  Wire.requestFrom(TOUCH_ADDR, 1);
  if (!Wire.available()) return false;
  uint8_t n = Wire.read();
  if (!(n & 0x0F)) return false;
  Wire.beginTransmission(TOUCH_ADDR); Wire.write(0x02); Wire.endTransmission(false);
  Wire.requestFrom(TOUCH_ADDR, 4);
  if (Wire.available() < 4) return false;
  uint8_t xh = Wire.read(), xl = Wire.read(), yh = Wire.read(), yl = Wire.read();
  *x = ((xh & 0x0F) << 8) | xl;
  *y = ((yh & 0x0F) << 8) | yl;
  return true;
}

// ============ MQTT ============
WiFiClient wc; PubSubClient mqtt(wc);
char eventTopic[64], cmdSub[64], camerasTopic[64], statusTopic[64];
struct CamItem { char id[40]; char name[80]; bool online; };
#define MAX_CAMS 8
CamItem cams[MAX_CAMS]; int camCount = 0;
char selectedCam[40] = {0};

void pubEvent(const char* name, const char* camId) {
  StaticJsonDocument<256> doc;
  doc["name"] = name;
  if (camId) doc["cam"] = camId;
  char buf[256]; serializeJson(doc, buf);
  mqtt.publish(eventTopic, buf);
}

void onMqtt(char* topic, byte* payload, unsigned int len) {
  char msg[1024]; unsigned int n = min(len, (unsigned int)1023);
  memcpy(msg, payload, n); msg[n] = 0;
  if (strstr(topic, "/cameras")) {
    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, msg) == DeserializationError::Ok) {
      JsonArray arr = doc["cameras"].as<JsonArray>();
      camCount = 0;
      for (JsonObject o : arr) {
        if (camCount >= MAX_CAMS) break;
        strlcpy(cams[camCount].id, o["id"] | "", 40);
        strlcpy(cams[camCount].name, o["name"] | "cam", 80);
        cams[camCount].online = o["online"] | false;
        camCount++;
      }
      Serial.printf("[mqtt] 相机列表 %d 台\n", camCount);
      if (camCount > 0) {
        // 首次选择第一台；之后每次收到列表都幂等地重发 relay.start，
        // 保证 MQTT 掉线重连后能重新订阅（relay 侧对重复 relay.start 无副作用）。
        bool stillThere = false;
        for (int i = 0; i < camCount; i++) {
          if (strcmp(cams[i].id, selectedCam) == 0) { stillThere = true; break; }
        }
        if (!stillThere) strlcpy(selectedCam, cams[0].id, 40);
        pubEvent("relay.start", selectedCam);
        Serial.printf("[auto] 选中 %s\n", selectedCam);
      }
    }
  }
}

void mqttReconnect() {
  while (!mqtt.connected()) {
    if (mqtt.connect(DEVICE_ID, DEVICE_ID, MQTT_PASSWORD, statusTopic, 1, true, "{\"state\":\"offline\",\"reason\":\"lost\"}")) {
      mqtt.publish(statusTopic, "{\"state\":\"online\"}", true);
      delay(300);
      mqtt.subscribe(cmdSub, 1); mqtt.subscribe(camerasTopic, 1);
      pubEvent("cams.list", nullptr);
    } else { delay(5000); }
  }
}

// ============ 主流程 ============
void setup() {
  Serial.begin(115200);
  snprintf(statusTopic, 64, "devices/%s/status", DEVICE_ID);
  snprintf(eventTopic, 64, "devices/%s/event", DEVICE_ID);
  snprintf(cmdSub, 64, "devices/%s/command/#", DEVICE_ID);
  snprintf(camerasTopic, 64, "devices/%s/cameras", DEVICE_ID);

  dec = (uint16_t*)heap_caps_malloc(DEC_W * DEC_H * 2, MALLOC_CAP_SPIRAM);
  rgb666 = (uint8_t*)heap_caps_malloc(FB_W * FB_H * 3, MALLOC_CAP_SPIRAM);
  recvBuf = (uint8_t*)heap_caps_malloc(MAX_FRAME, MALLOC_CAP_SPIRAM);
  showBuf = (uint8_t*)heap_caps_malloc(MAX_FRAME, MALLOC_CAP_SPIRAM);
  dispBuf = (uint8_t*)heap_caps_malloc(MAX_FRAME, MALLOC_CAP_SPIRAM);
  frameMutex = xSemaphoreCreateMutex();
  Serial.printf("[mem] dec=%p rgb=%p rx=%p PSRAM=%u\n", dec, rgb666, recvBuf, ESP.getFreePsram());

  pinMode(TFT_CS, OUTPUT); digitalWrite(TFT_CS, HIGH);
  pinMode(TFT_DC, OUTPUT); digitalWrite(TFT_DC, HIGH);
  pinMode(TFT_RST, OUTPUT);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);

  // IDF SPI + DMA（替代 Arduino SPI，数据段走 DMA）
  spi_bus_config_t buscfg = {};
  buscfg.mosi_io_num = TFT_MOSI;
  buscfg.miso_io_num = TFT_MISO;
  buscfg.sclk_io_num = TFT_SCK;
  buscfg.quadwp_io_num = -1;
  buscfg.quadhd_io_num = -1;
  buscfg.max_transfer_sz = FB_W * FB_H * 3;   // 460KB，DMA 单次上限
  spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
  spi_device_interface_config_t devcfg = {};
  devcfg.mode = 0;
  devcfg.clock_speed_hz = 40000000;           // 40MHz（datasheet 上限）
  devcfg.spics_io_num = -1;                   // CS 手动控制
  devcfg.queue_size = 1;
  spi_bus_add_device(SPI2_HOST, &devcfg, &spiHandle);

  Wire.begin(TOUCH_SDA, TOUCH_SCL);

  tftInit();
  tftFill(0, 0, W-1, H-1, 0xFC, 0x00, 0x00);  // 红屏确认
  Serial.println("[tft] ILI9488 18bit 红屏");
  delay(800);

  WiFi.mode(WIFI_STA); WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) { delay(500); }
  Serial.printf("[net] IP=%s\n", WiFi.localIP().toString().c_str());

  udpInit();
  xTaskCreatePinnedToCore(udpTask, "udp", 4096, NULL, 5, NULL, 0);  // 收包任务钉 core0
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(2048);
}

void loop() {
  if (!mqtt.connected()) mqttReconnect();
  mqtt.loop();
  // 消费"最新完整帧"（非阻塞拿锁，收包任务忙则跳过本趟）
  uint32_t len = 0;
  if (xSemaphoreTake(frameMutex, 0) == pdTRUE) {
    if (frameReady) { memcpy(dispBuf, showBuf, showLen); len = showLen; frameReady = false; }
    xSemaphoreGive(frameMutex);
  }
  if (len > 0) showFrame(dispBuf, len);
  if (millis() - lastFps > 5000) { Serial.printf("[fps] %u\n", fpsN); fpsN = 0; lastFps = millis(); }
}
