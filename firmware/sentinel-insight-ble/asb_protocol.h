// asb_protocol.h - InSight ASB protocol: CBOR reader, answer reassembly,
// requests. Part of sentinel-insight-ble (v0.7.7, /provider helpers v0.7.8).
//
// Included once, from the middle of the .ino, after the globals it uses.
// It lives in its own file so the Arduino build does not generate
// prototypes for these functions ahead of the types they use.

#pragma once

// ASB protocol functions (v0.7.7). See "ASB protocol" above.

// ---- Minimal CBOR reader: definite lengths only, which is all the InSight sends.

struct CborReader {
  const uint8_t* p;
  const uint8_t* end;
  bool ok;
};

// Reads an item's head. major: 0-7. For strings, arrays and maps, value is
// the length; for simple values and floats, info is the additional info.
bool cborHead(CborReader& r, uint8_t& major, uint64_t& value, uint8_t& info) {
  if (!r.ok || r.p >= r.end) { r.ok = false; return false; }
  uint8_t b = *r.p++;
  major = b >> 5;
  info = b & 0x1f;
  if (info < 24) { value = info; return true; }
  int n = info == 24 ? 1 : info == 25 ? 2 : info == 26 ? 4 : info == 27 ? 8 : 0;
  if (n == 0 || r.end - r.p < n) { r.ok = false; return false; }  // indefinite lengths: not supported
  value = 0;
  for (int i = 0; i < n; i++) value = (value << 8) | *r.p++;
  return true;
}

float cborHalfToFloat(uint16_t h) {
  int exponent = (h >> 10) & 0x1f;
  int mantissa = h & 0x3ff;
  float v;
  if (exponent == 0) v = ldexpf((float)mantissa, -24);
  else if (exponent == 31) v = mantissa == 0 ? INFINITY : NAN;
  else v = ldexpf((float)(mantissa + 1024), exponent - 25);
  return (h & 0x8000) ? -v : v;
}

void cborSkip(CborReader& r, int depth = 0) {
  uint8_t major, info;
  uint64_t value;
  if (depth > 8 || !cborHead(r, major, value, info)) { r.ok = false; return; }
  switch (major) {
    case 2: case 3:
      if ((uint64_t)(r.end - r.p) < value) { r.ok = false; return; }
      r.p += value;
      break;
    case 4:
      for (uint64_t i = 0; i < value && r.ok; i++) cborSkip(r, depth + 1);
      break;
    case 5:
      for (uint64_t i = 0; i < value * 2 && r.ok; i++) cborSkip(r, depth + 1);
      break;
    case 6:
      cborSkip(r, depth + 1);  // the tagged item
      break;
    default:
      break;  // integers, simple values and floats are complete after the head
  }
}

// Reads any item as text (strings as they are, numbers formatted, anything
// else as ""). Returns the number, or NAN if the item was not a number.
double cborReadScalar(CborReader& r, char* text, size_t textSize) {
  if (textSize > 0) text[0] = '\0';
  const uint8_t* start = r.p;
  uint8_t major, info;
  uint64_t value;
  if (!cborHead(r, major, value, info)) return NAN;

  double number = NAN;
  if (major == 0) number = (double)value;
  else if (major == 1) number = -1.0 - (double)value;
  else if (major == 7 && info == 25) number = cborHalfToFloat((uint16_t)value);
  else if (major == 7 && info == 26) { uint32_t bits = (uint32_t)value; float f; memcpy(&f, &bits, 4); number = f; }
  else if (major == 7 && info == 27) { double d; memcpy(&d, &value, 8); number = d; }
  else if (major == 3) {
    if ((uint64_t)(r.end - r.p) < value) { r.ok = false; return NAN; }
    copyText(text, textSize, r.p, (size_t)value);
    r.p += value;
    return NAN;
  } else if (major == 7) {
    if (info == 20) strlcpy(text, "false", textSize);
    else if (info == 21) strlcpy(text, "true", textSize);
    return NAN;
  } else {
    r.p = start;  // arrays, maps and the rest: skip whole
    cborSkip(r);
    return NAN;
  }
  if (!isnan(number) && textSize > 0) snprintf(text, textSize, "%.15g", number);
  return number;
}

// The ds5 uid of an InSight sensor, "insight:123456:SCD30_CO2", becomes the
// key the integration already knows, "insight::SCD30_CO2". Others are unchanged.
void tileKeyFromUid(const char* uid, char* key, size_t keySize) {
  if (strncmp(uid, "insight:", 8) == 0) {
    const char* last = strrchr(uid, ':');
    if (last != nullptr && last > uid + 7) {
      snprintf(key, keySize, "insight::%s", last + 1);
      return;
    }
  }
  strlcpy(key, uid, keySize);
}

void storeAsbValue(const char* uid, double value) {
  if (isnan(value)) return;
  const char* sensor = strrchr(uid, ':');
  if (strncmp(uid, "insight:", 8) != 0 || sensor == nullptr) return;
  sensor++;
  if (strcmp(sensor, "SCD30_CO2") == 0) latestCO2 = (float)value;
  else if (strcmp(sensor, "SCD30_TEMP") == 0) latestRoomTempF = (float)value;  // ds0 gives the unit as "F"
  else if (strcmp(sensor, "SCD30_HUM") == 0) latestHumidity = (float)value;
  else if (strcmp(sensor, "SGP30_TVOC") == 0) latestVOC = (float)value;
  else return;
  lastTelemetryMillis = millis();
  telemetryIdentityConfirmed = true;
}

// Decodes one whole dataset. Runs on the Bluetooth stack's task.
void decodeAsbDataset(uint16_t dataset, const uint8_t* data, size_t length) {
  CborReader r = { data, data + length, true };
  uint8_t major, info;
  uint64_t value;

  // Optional tags (the InSight starts with the "self-described CBOR" tag), then the map.
  do {
    if (!cborHead(r, major, value, info)) { bump(asbDecodeErrors); return; }
  } while (major == 6);
  if (major != 5) { bump(asbDecodeErrors); return; }
  uint64_t pairs = value;

  // Column numbers of the fields used, found in "f". -1 = absent.
  int colUid = -1, colValue = -1, colSlot = -1, colStatus = -1, colTitle = -1, colUnit = -1, colWidgetId = -1;
  bool haveFields = false;
  static Tile newTiles[MAX_TILES];  // static: too large for the Bluetooth task's stack
  uint8_t newTileCount = 0;
  bool valuesSeen = false;

  for (uint64_t i = 0; i < pairs && r.ok; i++) {
    char key[8];
    cborReadScalar(r, key, sizeof(key));
    if (!r.ok) break;

    if (strcmp(key, "f") == 0) {
      if (!cborHead(r, major, value, info) || major != 4) { r.ok = false; break; }
      for (uint64_t c = 0; c < value && r.ok; c++) {
        char name[24];
        cborReadScalar(r, name, sizeof(name));
        if (strcmp(name, "uid") == 0) colUid = c;
        else if (strcmp(name, "value") == 0) colValue = c;
        else if (strcmp(name, "slot") == 0) colSlot = c;
        else if (strcmp(name, "status") == 0) colStatus = c;
        else if (strcmp(name, "title") == 0) colTitle = c;
        else if (strcmp(name, "unit") == 0) colUnit = c;
        else if (strcmp(name, "widget_type_id") == 0) colWidgetId = c;
      }
      haveFields = true;
    } else if (strcmp(key, "r") == 0) {
      if (!haveFields || colUid < 0 || colValue < 0) { cborSkip(r); continue; }
      if (!cborHead(r, major, value, info) || major != 4) { r.ok = false; break; }
      for (uint64_t row = 0; row < value && r.ok; row++) {
        uint8_t rowMajor, rowInfo;
        uint64_t columns;
        if (!cborHead(r, rowMajor, columns, rowInfo) || rowMajor != 4) { r.ok = false; break; }
        char uid[48] = "", valueText[20] = "", title[24] = "", unit[12] = "", status[12] = "";
        double number = NAN, slot = NAN, widgetId = NAN;
        for (uint64_t c = 0; c < columns && r.ok; c++) {
          char scratch[48];
          if ((int)c == colUid) cborReadScalar(r, uid, sizeof(uid));
          else if ((int)c == colValue) number = cborReadScalar(r, valueText, sizeof(valueText));
          else if ((int)c == colSlot) slot = cborReadScalar(r, scratch, sizeof(scratch));
          else if ((int)c == colStatus) cborReadScalar(r, status, sizeof(status));
          else if ((int)c == colTitle) cborReadScalar(r, title, sizeof(title));
          else if ((int)c == colUnit) cborReadScalar(r, unit, sizeof(unit));
          else if ((int)c == colWidgetId) widgetId = cborReadScalar(r, scratch, sizeof(scratch));
          else cborSkip(r);
        }
        if (!r.ok) break;

        if (dataset == ASB_DATASET_VALUES) {
          storeAsbValue(uid, number);
          valuesSeen = true;
        } else if (dataset == ASB_DATASET_TILES && newTileCount < MAX_TILES && uid[0] != '\0') {
          Tile& t = newTiles[newTileCount++];
          t.index = isnan(slot) ? newTileCount - 1 : (uint8_t)slot;
          t.flag = strcmp(status, "ok") == 0 ? 1 : 0;
          t.id = isnan(widgetId) ? 0 : (uint8_t)widgetId;
          strlcpy(t.label, title, sizeof(t.label));
          tileKeyFromUid(uid, t.key, sizeof(t.key));
          strlcpy(t.value, valueText, sizeof(t.value));
          strlcpy(t.unit, unit, sizeof(t.unit));
          // The CO2 tile arrives with no unit; dataset 0 gives it as ppm.
          if (t.unit[0] == '\0' && strstr(t.key, "_CO2") != nullptr) strlcpy(t.unit, "ppm", sizeof(t.unit));
        }
      }
    } else {
      cborSkip(r);
    }
  }

  if (!r.ok) { bump(asbDecodeErrors); return; }
  bump(asbDatasetsDecoded);
  if (valuesSeen) bump(diag.telemetryPayloads);

  if (dataset == ASB_DATASET_TILES && newTileCount > 0) {
    if (captureMutex == nullptr || xSemaphoreTake(captureMutex, 0) != pdTRUE) return;
    memcpy(tiles, newTiles, sizeof(Tile) * newTileCount);
    tileCount = newTileCount;
    tilesMillis = millis();
    xSemaphoreGive(captureMutex);
  }
}

// One answer chunk from 0x002f. Runs on the Bluetooth stack's task.
void handleAsbChunk(const uint8_t* chunk, size_t length) {
  if (length < 14 || chunk[0] != 1) return;
  uint16_t dataset = chunk[2] | (chunk[3] << 8);
  uint32_t offset = chunk[4] | (chunk[5] << 8) | (chunk[6] << 16) | ((uint32_t)chunk[7] << 24);
  uint32_t total = chunk[8] | (chunk[9] << 8) | (chunk[10] << 16) | ((uint32_t)chunk[11] << 24);
  uint16_t size = chunk[12] | (chunk[13] << 8);
  if (14 + (size_t)size > length) return;

  AsbBuffer* buffer = nullptr;
  for (AsbBuffer& b : asbBuffers) {
    if (b.dataset == dataset) buffer = &b;
  }
  if (buffer == nullptr) return;
  if (total > buffer->capacity) { bump(asbDecodeErrors); return; }  // too large to hold

  // v0.7.8: a chunk already held (the same answer sent as a notification and
  // read as well) is ignored rather than starting the answer over.
  if (buffer->total == total && buffer->filled > 0 && offset + size <= buffer->filled) return;

  if (offset == 0) {
    buffer->total = total;
    buffer->filled = 0;
  }
  // Chunks must arrive in order and belong to the same answer.
  if (buffer->total != total || buffer->filled != offset || offset + size > total) {
    buffer->filled = 0;
    buffer->total = 0;
    return;
  }
  memcpy(buffer->data + offset, chunk + 14, size);
  buffer->filled += size;
  if (buffer->filled == total) {
    if (buffer == &asbBuffers[2]) {  // the /provider probe: kept whole for the page
      asbProbeLength = total;
      asbProbeOk = true;
      buffer->dataset = ASB_NO_DATASET;
      return;
    }
    decodeAsbDataset(dataset, buffer->data, total);
    buffer->filled = 0;
    buffer->total = 0;
  }
}

// Writes one value to a characteristic and waits for the InSight to confirm.
bool writeCharacteristic(uint16_t handle, const uint8_t* data, size_t length) {
  writeDone = false;
  writeStatus = -1;
  pendingWriteHandle = handle;
  bool ok = esp_ble_gattc_write_char(insightClient->getGattcIf(), insightClient->getConnId(), handle,
                                     length, (uint8_t*)data, ESP_GATT_WRITE_TYPE_RSP,
                                     ESP_GATT_AUTH_REQ_NONE) == ESP_OK &&
            waitForAnswer(writeDone, SUBSCRIBE_TIMEOUT_MS) && writeStatus == ESP_GATT_OK;
  pendingWriteHandle = 0;
  return ok;
}

// Asks the InSight to send the values and tiles datasets whenever they change.
bool asbSubscribe() {
  const uint8_t request[] = {
    'A', 'S', 'B', 'Q', 0x01,
    0x02, 0x01, 0x02,                 // subscribe to 2 datasets
    0xa0, 0x00,                       // chunks of 160 bytes, as the app asks
    0x00, 0x00, 0x00, 0x00,           // offset
    ASB_DATASET_VALUES, 0x00, ASB_DATASET_TILES, 0x00,
  };
  asbSubscribedAt = millis();
  return writeCharacteristic(asbRequestHandle, request, sizeof(request));
}

// Sets up the ASB protocol if this InSight has it. Returns true when the
// bridge is listening.
bool startAsb() {
  uint16_t requestHandle = 0, answerHandle = 0;
  uint8_t requestProperties = 0, answerProperties = 0;
  if (!findCharacteristicByUuid(ASB_REQUEST_UUID, requestHandle, requestProperties)) return false;
  if (!findCharacteristicByUuid(ASB_ANSWER_UUID, answerHandle, answerProperties)) return false;
  if (!(answerProperties & (ESP_GATT_CHAR_PROP_BIT_NOTIFY | ESP_GATT_CHAR_PROP_BIT_INDICATE))) return false;

  Serial.println("The InSight uses the ASB protocol (firmware 2026.11 or later).");
  for (AsbBuffer& b : asbBuffers) { b.total = 0; b.filled = 0; }
  asbRequestHandle = requestHandle;
  asbAnswerHandle = answerHandle;
  telemetryHandleInUse = answerHandle;
  telemetryReadable = false;  // answers come only after a request
  strlcpy(telemetrySourceUUID, ASB_ANSWER_UUID, sizeof(telemetrySourceUUID));
  diag.telemetryHandle = answerHandle;

  if (!subscribeCharacteristic(0, answerHandle, answerProperties, ASB_ANSWER_UUID)) return false;
  if (!asbSubscribe()) {
    Serial.println("ERROR: the InSight did not accept the subscription request.");
    return false;
  }
  asbMode = true;
  Serial.println("Subscribed to live values (dataset 1) and tiles (dataset 5).");
  return true;
}

// v0.7.8: reads one whole dataset into the probe slot, chunk by chunk, as the
// app does: write an op-1 request for the next offset, then read the answer.
// Runs on insightTask.
void asbReadDataset(uint16_t dataset) {
  AsbBuffer& slot = asbBuffers[2];
  slot.total = 0;
  slot.filled = 0;
  asbProbeOk = false;
  asbProbeLength = 0;
  slot.dataset = dataset;

  uint32_t offset = 0;
  for (int i = 0; i < 24 && linkUp && !asbProbeOk; i++) {
    const uint8_t request[] = {
      'A', 'S', 'B', 'Q', 0x01,
      0x01, 0x00, 0x01,                 // read one chunk of 1 dataset
      0xe0, 0x00,                       // up to 224 bytes, as the app asks
      (uint8_t)offset, (uint8_t)(offset >> 8), (uint8_t)(offset >> 16), (uint8_t)(offset >> 24),
      (uint8_t)dataset, (uint8_t)(dataset >> 8),
    };
    if (!writeCharacteristic(asbRequestHandle, request, sizeof(request))) break;
    vTaskDelay(pdMS_TO_TICKS(150));  // the answer may arrive as a notification
    if (!asbProbeOk && slot.filled <= offset) readCharacteristic(asbAnswerHandle, ASB_ANSWER_UUID);
    unsigned long start = millis();
    while (!asbProbeOk && slot.filled <= offset && linkUp && millis() - start < 2000) {
      vTaskDelay(pdMS_TO_TICKS(20));
    }
    diag.taskHeartbeatAt = millis();
    if (asbProbeOk || slot.filled <= offset) break;  // done, or no progress
    offset = slot.filled;
  }
  slot.dataset = ASB_NO_DATASET;
}

// ---- /provider page helpers (loop task): CBOR shown as readable text.

void cborAppendItem(CborReader& r, String& out, int depth) {
  uint8_t major, info;
  uint64_t value;
  const uint8_t* start = r.p;
  if (depth > 8 || !cborHead(r, major, value, info)) { r.ok = false; return; }
  if (major == 4 || major == 5) {
    out += major == 4 ? '[' : '{';
    for (uint64_t i = 0; i < value && r.ok; i++) {
      if (i > 0) out += ", ";
      cborAppendItem(r, out, depth + 1);
      if (major == 5) { out += ": "; cborAppendItem(r, out, depth + 1); }
    }
    out += major == 4 ? ']' : '}';
    return;
  }
  if (major == 6) { cborAppendItem(r, out, depth + 1); return; }
  r.p = start;
  char text[96];
  double number = cborReadScalar(r, text, sizeof(text));
  if (!isnan(number) || strcmp(text, "true") == 0 || strcmp(text, "false") == 0) { out += text; return; }
  if (text[0] == '\0') { out += "-"; return; }
  out += '"';
  out += text;
  out += '"';
}

// A dataset: {"v","ds","t","f":[names],"r":[[row]...]} shown as name = value lines.
void appendDatasetText(const uint8_t* data, size_t length, String& out) {
  CborReader r = { data, data + length, true };
  uint8_t major, info;
  uint64_t value;
  do {
    if (!cborHead(r, major, value, info)) { out += "  (not CBOR)\n"; return; }
  } while (major == 6);
  if (major != 5) { out += "  (not a dataset)\n"; return; }

  const int MAX_FIELDS = 48;
  String names[MAX_FIELDS];
  int fieldCount = 0;
  for (uint64_t i = 0; i < value && r.ok; i++) {
    char key[8];
    cborReadScalar(r, key, sizeof(key));
    if (strcmp(key, "f") == 0) {
      uint64_t n;
      if (!cborHead(r, major, n, info) || major != 4) { r.ok = false; break; }
      for (uint64_t c = 0; c < n && r.ok; c++) {
        char name[48];
        cborReadScalar(r, name, sizeof(name));
        if (fieldCount < MAX_FIELDS) names[fieldCount++] = name;
      }
    } else if (strcmp(key, "r") == 0) {
      uint64_t rows;
      if (!cborHead(r, major, rows, info) || major != 4) { r.ok = false; break; }
      if (rows == 0) out += "  (no rows)\n";
      for (uint64_t row = 0; row < rows && r.ok; row++) {
        uint64_t columns;
        if (!cborHead(r, major, columns, info) || major != 4) { r.ok = false; break; }
        out += "  row ";
        out += String((unsigned long)(row + 1));
        out += "\n";
        for (uint64_t c = 0; c < columns && r.ok; c++) {
          out += "    ";
          out += c < (uint64_t)fieldCount ? names[c] : String("field ") + String((unsigned long)c);
          out += " = ";
          cborAppendItem(r, out, 0);
          out += "\n";
        }
      }
    } else {
      out += "  ";
      out += key;
      out += " = ";
      cborAppendItem(r, out, 0);
      out += "\n";
    }
  }
  if (!r.ok) out += "  (could not read all of it)\n";
}
