#include <Arduino.h>
#include <atomic>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <HTTPClient.h>
#include <TFT_eSPI.h>
#include <tjpgd.h>  // Streaming JPEG decoder from TJpg_Decoder.
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <time.h>
#include "MetRootCA.h"

constexpr char SSID[] = "YOUR_WIFI_NAME";
constexpr char WIFI_PASSWORD[] = "";
constexpr int LEFT_BUTTON = 0;
constexpr int RIGHT_BUTTON = 35;
constexpr int SERVO_PIN = 25;

// SG90 is the default. Set this to true only after installing a positional 270-degree servo.
constexpr bool USE_270_SERVO = false;
constexpr bool INCREASING_PULSE_IS_COUNTERCLOCKWISE = true;
constexpr int SERVO_US_MIN = USE_270_SERVO ? 500 : 750;
constexpr int SERVO_US_MAX = USE_270_SERVO ? 2500 : 2250;
constexpr int SERVO_CENTER_US = 1500;

constexpr char MET_BASE[] = "https://collectionapi.metmuseum.org/public/collection/";
constexpr size_t MAX_IMAGE_BYTES = 384 * 1024;
constexpr int SEARCH_PAGE_SIZE = 32;
constexpr int MAX_SEARCH_RESULTS = 10000;  // Met v1.1 pagination boundary.
constexpr int MAX_ATTEMPTS = 6;
constexpr unsigned long DEBOUNCE_MS = 65;

enum CategoryIndex { PAINTINGS, CERAMICS, SCULPTURE, TEXTILES, FURNITURE, JEWELRY, OTHERS, CATEGORY_COUNT };

struct Category {
  const char* label;
  const char* medium;
  int angle;    // Two-row layout with a positional 270-degree servo.
  int sg90PulseUs;  // Single sweep with the SG90.
  int estimatedResults;  // Startup estimate, replaced by the first live result count.
};

// Face-on angles from horizontal right. Positive is counterclockwise.
// At 1500 us, mount the single pointer horizontally to the right.
constexpr Category CATEGORIES[] = {
    {"Paintings", "Paintings", 60, 1500, 2198},  // upper right
    {"Ceramics", "Ceramics", 90, 1750, 3754},  // upper center
    {"Sculpture", "Sculpture", 120, 2000, 8176},  // upper left
    {"Textiles", "Textiles", -120, 750, 475},  // lower left
    {"Furniture", "Furniture", -60, 1000, 1130},  // lower right
    {"Jewelry", "Jewelry", -90, 1250, 1114},  // lower center
    {"Others", nullptr, 0, 2125, 34615},  // Keep the SG90 away from its sweep endpoint.
};

#include "MetOfflineArt.h"

constexpr int SCREEN_WIDTH = 240;
constexpr int PHOTO_HEIGHT = 84;
alignas(4) static uint16_t photoPixels[SCREEN_WIDTH * PHOTO_HEIGHT];

TFT_eSPI tft;
Servo pointer;
int lastObjectId = -1;
bool buttonsArmed = false;
unsigned long buttonChangedAt = 0;
bool wasPressed = false;

struct Artwork {
  int id = -1;
  String title;
  String number;
  String classification;
  String objectName;
  String imageUrl;
};

enum class FetchStatus { Ready, NetworkUnavailable, NoArtwork };

struct FetchResult {
  FetchStatus status;
  int category;
};

struct SearchPage {
  int ids[SEARCH_PAGE_SIZE];
  int count = 0;
  int total = 0;
};

// The worker owns the photo buffer and its metadata until it posts a result.
// The display owns them until it requests another preload.
QueueHandle_t fetchResults = nullptr;
TaskHandle_t preloadWorker = nullptr;
Artwork preparedArtwork;
bool preloading = false;
constexpr int RECENT_COUNT = 24;
std::atomic<int> recentIds[RECENT_COUNT]{};
int recentIndex = 0;

constexpr int pulseForDialAngle(int angle) {
  const int signedAngle = INCREASING_PULSE_IS_COUNTERCLOCKWISE ? angle : -angle;
  return SERVO_CENTER_US + (signedAngle * 1000 + (signedAngle >= 0 ? 67 : -67)) / 135;
}

static_assert(!USE_270_SERVO || (pulseForDialAngle(-120) >= SERVO_US_MIN &&
              pulseForDialAngle(-120) <= SERVO_US_MAX &&
              pulseForDialAngle(120) >= SERVO_US_MIN &&
              pulseForDialAngle(120) <= SERVO_US_MAX), "Dial must stay inside servo range");

static void status(const char* line, const char* help = "") {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(line, tft.width() / 2, tft.height() / 2 - 10, 2);
  tft.drawString(help, tft.width() / 2, tft.height() / 2 + 13, 2);
}

static void movePointer(int category) {
  const Category& target = CATEGORIES[category];
  const int pulse = USE_270_SERVO ? pulseForDialAngle(target.angle) : target.sg90PulseUs;
  pointer.writeMicroseconds(pulse);
  Serial.printf("Pointer: %s (%d us)\n", CATEGORIES[category].label, pulse);
}

static bool connectToInternet() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.begin(SSID, WIFI_PASSWORD);
    const unsigned long started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < 12000) {
      delay(100);
    }
    if (WiFi.status() != WL_CONNECTED) return false;
  }

  // TLS certificate validation needs a current clock.
  if (time(nullptr) < 1700000000) {
    configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    const unsigned long started = millis();
    while (time(nullptr) < 1700000000 && millis() - started < 8000) {
      delay(100);
    }
  }
  return time(nullptr) >= 1700000000;
}

static bool openGet(WiFiClientSecure& client, HTTPClient& http, const String& url) {
  client.setCACert(MET_ROOT_CA);
  if (!http.begin(client, url)) return false;
  http.useHTTP10(true);  // Allows JSON to be parsed directly from the response stream.
  http.setConnectTimeout(4500);
  http.setTimeout(4500);
  int code = http.GET();
  if (code == HTTP_CODE_OK) return true;
  Serial.printf("GET failed (%d): %s\n", code, url.c_str());
  return false;
}

static bool searchPage(int category, int department, int offset, SearchPage& page) {
  const int limit = min(SEARCH_PAGE_SIZE, MAX_SEARCH_RESULTS - offset);
  String url = String(MET_BASE) + "v1.1/search?isOnView=true&hasImages=true&limit=" +
               limit;
  if (CATEGORIES[category].medium) url += String("&medium=") + CATEGORIES[category].medium;
  if (department != 0) url += "&departmentId=" + String(department);
  url += "&offset=" + String(offset);
  WiFiClientSecure client;
  HTTPClient http;
  if (!openGet(client, http, url)) return false;

  JsonDocument data;
  const auto error = deserializeJson(data, http.getStream());
  http.end();
  if (error) return false;

  page.count = 0;
  page.total = data["total"] | 0;
  for (JsonVariant value : data["objectIDs"].as<JsonArray>()) {
    if (page.count == SEARCH_PAGE_SIZE) break;
    int id = value | -1;
    if (id > 0) page.ids[page.count++] = id;
  }
  return true;
}

static bool loadArtwork(int id, Artwork& artwork) {
  WiFiClientSecure client;
  HTTPClient http;
  if (!openGet(client, http, String(MET_BASE) + "v1/objects/" + id)) return false;

  JsonDocument fields;
  fields["title"] = true;
  fields["accessionNumber"] = true;
  fields["classification"] = true;
  fields["objectName"] = true;
  fields["primaryImageSmall"] = true;
  JsonDocument data;
  const auto error = deserializeJson(data, http.getStream(), DeserializationOption::Filter(fields));
  http.end();
  if (error) return false;

  artwork.id = id;
  artwork.title = data["title"] | "";
  artwork.number = data["accessionNumber"] | "";
  artwork.classification = data["classification"] | "";
  artwork.objectName = data["objectName"] | "";
  artwork.imageUrl = data["primaryImageSmall"] | "";
  return artwork.title.length() && artwork.number.length() &&
         artwork.imageUrl.startsWith("https://images.metmuseum.org/");
}

static bool matchesCategory(const Artwork& artwork, int category) {
  String classification = artwork.classification;
  String name = artwork.objectName;
  classification.toLowerCase();
  name.toLowerCase();
  const bool painting = classification.indexOf("painting") >= 0;
  const bool ceramics = classification.indexOf("ceramic") >= 0;
  const bool sculpture = classification.indexOf("sculpture") >= 0;
  const bool textiles = classification.indexOf("textile") >= 0;
  // Some pieces of jewelry are catalogued under their material.
  const bool jewelry = name != "bowl" && name != "vessel" &&
      (classification.indexOf("jewelry") >= 0 || name.indexOf("earring") >= 0 ||
       name.indexOf("necklace") >= 0 || name.indexOf("bracelet") >= 0 ||
       name.indexOf("pendant") >= 0 || name.indexOf("hair ornament") >= 0);
  const bool table = name.indexOf("table") >= 0 && name != "tablet" &&
                     !name.endsWith(" tablet") && !name.startsWith("tablet ");
  const bool furniture = !painting && !ceramics && !sculpture && !textiles && !jewelry &&
      (classification.indexOf("furniture") >= 0 || name.indexOf("chair") >= 0 ||
       name.indexOf("cabinet") >= 0 || name.indexOf("stool") >= 0 ||
       table || name.indexOf("bench") >= 0);
  const bool matched[] = {painting, ceramics, sculpture, textiles, furniture, jewelry};
  if (category != OTHERS) return matched[category];
  for (bool kind : matched) {
    if (kind) return false;
  }
  return classification.length() > 0;
}

struct JpegStream {
  NetworkClient& input;
  size_t remaining;
  unsigned long startedAt;
  unsigned long lastDataAt;
  int x;
  int y;
};

// The secure socket may temporarily have no bytes between TLS records.
// Read only available data and wait for more instead of treating a gap as EOF.
// TJpgDec passes a null destination when it needs to skip a JPEG marker.
static size_t readJpeg(JDEC* decoder, uint8_t* destination, size_t count) {
  auto& image = *static_cast<JpegStream*>(decoder->device);
  uint8_t discard[64];
  const size_t toRead = min(count, image.remaining);
  size_t read = 0;
  while (read < toRead) {
    const unsigned long now = millis();
    if (now - image.startedAt >= 20000 || now - image.lastDataAt >= 4500) break;

    const int available = image.input.available();
    if (available <= 0) {
      delay(1);
      continue;
    }

    size_t chunk = min(toRead - read, static_cast<size_t>(available));
    if (!destination) chunk = min(chunk, sizeof(discard));
    const int received = image.input.read(destination ? destination + read : discard, chunk);
    if (received <= 0) {
      delay(1);
      continue;
    }
    read += static_cast<size_t>(received);
    image.lastDataAt = millis();
  }
  image.remaining -= read;
  return read;
}

static int drawJpegBlock(JDEC* decoder, void* pixels, JRECT* block) {
  const auto& image = *static_cast<const JpegStream*>(decoder->device);
  const int x = image.x + block->left;
  const int y = image.y + block->top;
  const int width = block->right - block->left + 1;
  const int height = block->bottom - block->top + 1;
  if (x < 0 || y < 0 || x + width > SCREEN_WIDTH || y + height > PHOTO_HEIGHT) return 0;

  // Decode candidate images off-screen. A failed attempt never reaches the display.
  const auto* source = static_cast<const uint16_t*>(pixels);
  for (int row = 0; row < height; ++row) {
    memcpy(photoPixels + (y + row) * SCREEN_WIDTH + x,
           source + row * width, width * sizeof(uint16_t));
  }
  return 1;
}

static void drawFitLine(String line, int y) {
  if (tft.textWidth(line, 2) > tft.width() - 8) {
    while (line.length() && tft.textWidth(line + "...", 2) > tft.width() - 8) {
      line.remove(line.length() - 1);
    }
    line += "...";
  }
  tft.drawString(line, tft.width() / 2, y, 2);
}

static bool decodeArtworkPhoto(const Artwork& artwork) {
  WiFiClientSecure client;
  HTTPClient http;
  if (!openGet(client, http, artwork.imageUrl)) return false;

  const int length = http.getSize();
  if (length == 0 || (length > 0 && static_cast<size_t>(length) > MAX_IMAGE_BYTES)) return false;

  NetworkClient& input = http.getStream();
  const size_t byteBudget = length > 0 ? static_cast<size_t>(length) : MAX_IMAGE_BYTES;
  const unsigned long started = millis();
  JpegStream image{input, byteBudget, started, started, 0, 0};
  alignas(4) static uint8_t workspace[TJPGD_WORKSPACE_SIZE];
  JDEC decoder{};
  decoder.swap = 1;  // Matches the TFT_eSPI display's byte order.
  const JRESULT header = jd_prepare(&decoder, readJpeg, workspace, sizeof(workspace), &image);
  if (header != JDR_OK || !decoder.width || !decoder.height) {
    Serial.printf("JPEG header failed (%d) at %u bytes: %s\n", header,
                  static_cast<unsigned>(byteBudget - image.remaining), artwork.imageUrl.c_str());
    return false;
  }

  int scale = 0;
  while (scale < 3 &&
         ((decoder.width >> scale) > SCREEN_WIDTH || (decoder.height >> scale) > PHOTO_HEIGHT)) {
    ++scale;
  }
  const int drawnWidth = decoder.width >> scale;
  const int drawnHeight = decoder.height >> scale;
  if (drawnWidth <= 0 || drawnHeight <= 0 ||
      drawnWidth > SCREEN_WIDTH || drawnHeight > PHOTO_HEIGHT) return false;

  image.x = (SCREEN_WIDTH - drawnWidth) / 2;
  image.y = (PHOTO_HEIGHT - drawnHeight) / 2;
  memset(photoPixels, 0, sizeof(photoPixels));
  const JRESULT drawing = jd_decomp(&decoder, drawJpegBlock, scale);
  http.end();
  if (drawing != JDR_OK) {
    Serial.printf("JPEG drawing failed (%d) at %u/%u bytes after %lu ms: %s\n",
                  drawing, static_cast<unsigned>(byteBudget - image.remaining),
                  static_cast<unsigned>(byteBudget), millis() - started, artwork.imageUrl.c_str());
    return false;
  }
  return true;
}

static void displayArtwork(const Artwork& artwork, const uint16_t* pixels, int width, int height) {
  // Commit the whole photo only after decoding one complete artwork.
  if (width != SCREEN_WIDTH || height != PHOTO_HEIGHT) {
    tft.fillRect(0, 0, SCREEN_WIDTH, PHOTO_HEIGHT, TFT_BLACK);
  }
  tft.pushImage((SCREEN_WIDTH - width)/2, (PHOTO_HEIGHT - height)/2, width, height, pixels);
  tft.fillRect(0, PHOTO_HEIGHT, SCREEN_WIDTH, tft.height() - PHOTO_HEIGHT, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);

  String firstLine = artwork.title;
  String secondLine;
  if (tft.textWidth(firstLine, 2) > SCREEN_WIDTH - 8) {
    int space = firstLine.lastIndexOf(' ');
    while (space > 0 && tft.textWidth(firstLine.substring(0, space), 2) > SCREEN_WIDTH - 8) {
      space = firstLine.lastIndexOf(' ', space - 1);
    }
    if (space > 0) {
      secondLine = firstLine.substring(space + 1);
      firstLine.remove(space);
    }
  }
  drawFitLine(firstLine, PHOTO_HEIGHT + 1);
  if (secondLine.length()) drawFitLine(secondLine, PHOTO_HEIGHT + 17);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  drawFitLine("ID " + String(artwork.id), PHOTO_HEIGHT + (secondLine.length() ? 34 : 22));
}

static bool recentlyShown(int id) {
  for (const auto& recent : recentIds) {
    if (recent.load() == id) return true;
  }
  return false;
}

static bool fetchCategoryArtwork(int category, int skipId) {
  // The broad query and four relevant departments give Others a wider range
  // of public, on-view records within the API's per-query pagination limit.
  constexpr int otherDepartments[] = {0, 4, 9, 18, 19};
  constexpr int otherEstimates[] = {34615, 1024, 93, 573, 296};
  constexpr int otherPoolCount = sizeof(otherDepartments) / sizeof(otherDepartments[0]);
  static int knownCounts[CATEGORY_COUNT] = {};
  static int knownOtherCounts[otherPoolCount] = {};
  const int pool = category == OTHERS ? esp_random() % otherPoolCount : 0;
  const int department = category == OTHERS ? otherDepartments[pool] : 0;
  int& knownCount = category == OTHERS ? knownOtherCounts[pool] : knownCounts[category];
  const int estimate = category == OTHERS ? otherEstimates[pool] : CATEGORIES[category].estimatedResults;
  SearchPage page;
  const int count = knownCount > 0 ? knownCount : estimate;
  const int range = min(count, MAX_SEARCH_RESULTS);
  const int offset = esp_random() % max(1, range - SEARCH_PAGE_SIZE + 1);
  if (!searchPage(category, department, offset, page)) return false;
  knownCount = page.total;

  // Recover if the live result set shrank since the last count.
  if (page.count == 0 && offset > 0 && page.total > 0) {
    if (!searchPage(category, department, 0, page)) return false;
    knownCount = page.total;
  }

  // Shuffle within the batch without another search request for every retry.
  int attempts = 0;
  const unsigned long started = millis();
  while (page.count && attempts < MAX_ATTEMPTS && millis() - started < 15000) {
    const int index = esp_random() % page.count;
    const int id = page.ids[index];
    page.ids[index] = page.ids[--page.count];
    if (id == skipId || recentlyShown(id)) continue;
    ++attempts;

    Artwork candidate;
    if (!loadArtwork(id, candidate) || !matchesCategory(candidate, category)) continue;
    if (!decodeArtworkPhoto(candidate)) continue;
    preparedArtwork = candidate;
    Serial.printf("Preloaded Met object %d (%s)\n", candidate.id, CATEGORIES[category].label);
    return true;
  }
  return false;
}

static void artworkPreloadTask(void*) {
  for (;;) {
    uint32_t skipId = 0;
    xTaskNotifyWait(0, UINT32_MAX, &skipId, portMAX_DELAY);
    const int category = esp_random() % CATEGORY_COUNT;
    FetchResult result{FetchStatus::NetworkUnavailable, category};
    if (connectToInternet()) {
      result.status = fetchCategoryArtwork(category, static_cast<int>(skipId)) ?
                      FetchStatus::Ready : FetchStatus::NoArtwork;
    }
    if (result.status != FetchStatus::Ready) {
      Serial.printf("Preload failed (%d) for %s\n", static_cast<int>(result.status), CATEGORIES[category].label);
    }
    xQueueSend(fetchResults, &result, portMAX_DELAY);
  }
}

static void startPreload() {
  if (!preloadWorker) return;
  preloading = true;
  xTaskNotify(preloadWorker, static_cast<uint32_t>(max(0, lastObjectId)), eSetValueWithOverwrite);
}

struct OfflineJpeg {
  const uint8_t* bytes;
  size_t remaining;
  int width;
};

static uint16_t cachedPixels[76 * 64];

static size_t readOfflineJpeg(JDEC* decoder, uint8_t* buffer, size_t length) {
  auto& source = *static_cast<OfflineJpeg*>(decoder->device);
  size_t used = min(length, source.remaining);
  if (buffer) memcpy(buffer, source.bytes, used);
  source.bytes += used;
  source.remaining -= used;
  return used;
}

static int drawOfflineBlock(JDEC* decoder, void* pixels, JRECT* block) {
  const auto& source = *static_cast<OfflineJpeg*>(decoder->device);
  const int width = block->right - block->left + 1;
  const auto* rgb = static_cast<const uint16_t*>(pixels);
  for (int y = block->top; y <= block->bottom; ++y) {
    memcpy(cachedPixels + y * source.width + block->left, rgb, width * sizeof(uint16_t));
    rgb += width;
  }
  return 1;
}

static void markShown(int id) {
  lastObjectId = id;
  recentIds[recentIndex].store(id);
  recentIndex = (recentIndex + 1) % RECENT_COUNT;
}

static bool showCachedArtwork() {
  constexpr int count = sizeof(offlineArtworks) / sizeof(offlineArtworks[0]);
  const int start = esp_random() % count;
  alignas(4) static uint8_t workspace[TJPGD_WORKSPACE_SIZE];
  for (int step = 0; step < count; ++step) {
    const OfflineArtwork& cached = offlineArtworks[(start + step) % count];
    if (recentlyShown(cached.id)) continue;
    OfflineJpeg image{cached.jpeg, cached.size, 0};
    JDEC decoder{};
    decoder.swap = 1;
    if (jd_prepare(&decoder, readOfflineJpeg, workspace, sizeof(workspace), &image) != JDR_OK ||
        !decoder.width || !decoder.height || decoder.width > 76 || decoder.height > 64) continue;
    image.width = decoder.width;
    if (jd_decomp(&decoder, drawOfflineBlock, 0) != JDR_OK) continue;

    Artwork artwork;
    artwork.id = cached.id;
    artwork.title = cached.title;
    displayArtwork(artwork, cachedPixels, decoder.width, decoder.height);
    movePointer(cached.category);
    markShown(artwork.id);
    Serial.printf("Cached Met object %d\n", artwork.id);
    return true;
  }
  return false;
}

static void requestArtwork() {
  FetchResult result;
  if (fetchResults && xQueueReceive(fetchResults, &result, 0) == pdTRUE) {
    preloading = false;
    if (result.status == FetchStatus::Ready && !recentlyShown(preparedArtwork.id)) {
      displayArtwork(preparedArtwork, photoPixels, SCREEN_WIDTH, PHOTO_HEIGHT);
      movePointer(result.category);
      markShown(preparedArtwork.id);
      Serial.printf("Live Met object %d\n", lastObjectId);
      startPreload();
      return;
    }
  }
  if (!showCachedArtwork() && lastObjectId < 0) status("Could not load artwork", "Press to retry");
  if (!preloading) startPreload();
}

void setup() {
  Serial.begin(115200);
  tft.init();
  tft.setRotation(1);
  pinMode(LEFT_BUTTON, INPUT_PULLUP);
  pinMode(RIGHT_BUTTON, INPUT);  // GPIO35 is input-only and uses the board's pull-up.
  WiFi.mode(WIFI_STA);
  pointer.setPeriodHertz(50);
  pointer.attach(SERVO_PIN, SERVO_US_MIN, SERVO_US_MAX);
  pointer.writeMicroseconds(SERVO_CENTER_US);
  status("Met Art Roulette", "Press either button");
  fetchResults = xQueueCreate(1, sizeof(FetchResult));
  if (fetchResults && xTaskCreate(artworkPreloadTask, "met-preload", 8192, nullptr, 1,
                                  &preloadWorker) == pdPASS) {
    startPreload();
  } else {
    status("Preload unavailable");
  }
}

void loop() {
  // Manual calibration without Wi-Fi from the 115200-baud Serial Monitor.
  if (Serial.available()) {
    int key = Serial.read();
    if (key >= '1' && key <= '7') {
      constexpr int order270[] = {SCULPTURE, CERAMICS, PAINTINGS, TEXTILES, JEWELRY, FURNITURE, OTHERS};
      constexpr int orderSG90[] = {TEXTILES, FURNITURE, JEWELRY, PAINTINGS, CERAMICS, SCULPTURE, OTHERS};
      const int category = (USE_270_SERVO ? order270 : orderSG90)[key - '1'];
      movePointer(category);
      status(CATEGORIES[category].label, "Dial calibration");
    }
  }

  const bool pressed = digitalRead(LEFT_BUTTON) == LOW || digitalRead(RIGHT_BUTTON) == LOW;
  if (pressed != wasPressed) {
    wasPressed = pressed;
    buttonChangedAt = millis();
  }
  if (millis() - buttonChangedAt >= DEBOUNCE_MS) {
    if (!pressed) buttonsArmed = true;
    if (pressed && buttonsArmed) {
      buttonsArmed = false;
      requestArtwork();
    }
  }
  delay(5);
}
