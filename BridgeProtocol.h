#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace horizon3 {
constexpr size_t kRequestBytes = 32;
constexpr size_t kReplyBytes = 512;
constexpr size_t kSessionChars = 16;
constexpr size_t kIdChars = 16;
constexpr size_t kNtpHostChars = 253;
constexpr int32_t kMaxUtcOffset = 86400;
constexpr size_t kTimestampFrameBytes = 16;

struct Request {
  uint32_t generation;
  char id[kIdChars + 1];
  uint8_t bytes[kRequestBytes];
  size_t len;
  char ntpHost[kNtpHostChars + 1];  // Empty when sync is disabled for this request.
  int32_t utcOffset;
  bool syncOnly;
};

inline int hexDigit(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline bool asciiAlnum(uint8_t c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool parseClockSettings(const uint8_t* data, size_t len, Request& request) {
  const auto* separator = static_cast<const uint8_t*>(memchr(data, ' ', len));
  if (!separator) return false;
  const size_t hostLen = separator - data;
  if (!hostLen || hostLen > kNtpHostChars) return false;
  size_t label = 0;
  for (size_t i = 0; i < hostLen; ++i) {
    if (data[i] == '.') {
      if (!label || data[i - 1] == '-') return false;
      label = 0;
    } else {
      if ((!asciiAlnum(data[i]) && (data[i] != '-' || !label)) || ++label > 63) return false;
    }
  }
  if (!label || data[hostLen - 1] == '-') return false;

  const auto* digit = separator + 1;
  const auto* end = data + len;
  const bool negative = digit != end && *digit == '-';
  if (negative) ++digit;
  if (digit == end || end - digit > 5) return false;
  int32_t value = 0;
  for (; digit != end; ++digit) {
    if (*digit < '0' || *digit > '9') return false;
    value = value * 10 + (*digit - '0');
  }
  if (value > kMaxUtcOffset) return false;
  memcpy(request.ntpHost, data, hostLen);
  request.ntpHost[hostLen] = 0;
  request.utcOffset = negative ? -value : value;
  return true;
}

inline bool parseRequest(const uint8_t* message, size_t size, const char* session, Request& request) {
  constexpr size_t offset = kSessionChars + 1 + kIdChars + 1;
  if (size < offset + 4 || size > offset + 2 * kRequestBytes + 1 + kNtpHostChars + 1 + 6 ||
      memcmp(session, message, kSessionChars) != 0 || message[kSessionChars] != ' ' ||
      message[offset - 1] != ' ') return false;
  const auto* suffix = static_cast<const uint8_t*>(memchr(message + offset, ' ', size - offset));
  const size_t commandLen = suffix ? static_cast<size_t>(suffix - message) - offset : size - offset;
  request.syncOnly = commandLen == 4 && memcmp(message + offset, "SYNC", 4) == 0;
  if (request.syncOnly ? !suffix : (commandLen < 6 || commandLen % 2 || commandLen > 2 * kRequestBytes)) {
    return false;
  }
  request.ntpHost[0] = 0;
  request.utcOffset = 0;
  if (suffix && !parseClockSettings(suffix + 1, message + size - suffix - 1, request)) return false;
  for (size_t i = 0; i < kIdChars; ++i) {
    const uint8_t c = message[kSessionChars + 1 + i];
    if (hexDigit(c) < 0 || (c >= 'A' && c <= 'F')) return false;
    request.id[i] = static_cast<char>(c);
  }
  request.id[kIdChars] = 0;
  request.len = request.syncOnly ? 0 : commandLen / 2;
  for (size_t i = 0; i < request.len; ++i) {
    const int high = hexDigit(message[offset + 2 * i]);
    const int low = hexDigit(message[offset + 2 * i + 1]);
    if (high < 0 || low < 0) return false;
    request.bytes[i] = static_cast<uint8_t>((high << 4) | low);
  }
  return true;
}

// Generated internally; do not allow arbitrary timestamp frames through MQTT.
inline bool timestampFrame(uint64_t utcMs, int32_t utcOffset, uint8_t (&frame)[kTimestampFrameBytes]) {
  constexpr uint64_t earliest = UINT64_C(1704067200000);  // 2024-01-01; reject unset clocks.
  constexpr uint64_t latest = UINT64_C(4294967296000);    // MCU's 32-bit seconds range.
  if (utcOffset < -kMaxUtcOffset || utcOffset > kMaxUtcOffset || utcMs < earliest || utcMs >= latest) {
    return false;
  }
  const uint64_t localMs = static_cast<int64_t>(utcMs) + static_cast<int64_t>(utcOffset) * 1000;
  if (localMs >= latest) return false;
  frame[0] = 0xAA;
  frame[1] = 0x88;
  frame[2] = 13;
  frame[3] = 0x87;
  frame[4] = 1;
  frame[5] = 2;  // Select Mobile Phone before applying the timestamp. Do not write the clock format.
  frame[6] = 0x88;
  frame[7] = 8;
  for (unsigned i = 0; i < 8; ++i) frame[8 + i] = static_cast<uint8_t>(localMs >> (8 * i));
  return true;
}

inline bool isAlarmTime(const uint8_t* tlv, uint8_t tag) {
  return tlv[0] == tag && tlv[1] == 3 && tlv[2] < 24 && tlv[3] < 60 && tlv[4] < 60;
}

// Only permit commands implemented by the integration. No BLE passthrough/DFU.
inline bool isAllowed(const Request& request) {
  if (request.syncOnly) return request.len == 0 && request.ntpHost[0];
  if (request.len < 3 || request.bytes[0] != 0xAA || request.bytes[2] != request.len - 3) return false;
  const uint8_t* p = request.bytes + 3;
  const size_t n = request.len - 3;
  switch (request.bytes[1]) {
    case 0x78: return n == 1 && (p[0] == 0x00 || p[0] == 0x02);
    case 0x7A: case 0x86: case 0x8A: return n == 0;
    case 0x77:
      return n == 3 && p[0] == 0x71 && p[1] == 1 &&
             (p[2] == 0xC7 || p[2] == 0xC8 || p[2] == 0xCA || p[2] == 0xCB);
    case 0x80:
      return n == 3 && p[1] == 1 &&
             ((p[0] == 0x71 && p[2] <= 1) || ((p[0] == 0x72 || p[0] == 0x73) && p[2] <= 100));
    case 0x88:
      if (n == 4 && p[1] == 2) {
        return (p[0] == 0x83 || p[0] == 0x84 || (p[0] >= 0x90 && p[0] <= 0x93)) &&
               p[2] < 24 && p[3] < 60;
      }
      if (n != 3 || p[1] != 1) return false;
      switch (p[0]) {
        case 0x81: case 0x85: return p[2] <= 100;
        case 0x82: return p[2] <= 1;
        case 0x89: return p[2] == 1 || p[2] == 2;
        case 0x94: return p[2] == 1 || p[2] == 2 || p[2] == 4;
        default: return false;
      }
    case 0x89:
      if (n < 3 || p[0] != 0x71 || p[1] != 1) return false;
      if (p[2] == 0xC6) return n == 6 && p[3] == 0x7E && p[4] == 1 && p[5] <= 1;
      if (p[2] != 0xC2) return false;
      if (n == 10 && p[3] == 0x78 && p[4] == 1 && p[5] <= 1 && p[6] == 0x72 && p[7] == 2) return true;
      if (n < 10 || p[3] != 0x72 || p[4] != 2) return false;
      switch (p[7]) {
        case 0x74:
          return p[8] == 1 && ((n == 10 && p[9] >= 1 && p[9] <= 4) ||
                 (n == 13 && p[9] == 0xC1 && p[10] == 0x75 && p[11] == 1 && p[12] && p[12] <= 0x7F));
        case 0x76:
          return (n == 12 || n == 17) && isAlarmTime(p + 7, 0x76) &&
                 (n == 12 || isAlarmTime(p + 12, 0x7C));
        case 0x77:
          if (p[8] != 1) return false;
          return (n == 13 && p[9] == 0 && p[10] == 0x7D && p[11] == 1 && p[12] == 0) ||
                 (n == 18 && p[9] == 1 && isAlarmTime(p + 10, 0x7C) &&
                  p[15] == 0x7D && p[16] == 1 && p[17] == 1);
        case 0x79: return n == 10 && p[8] == 1 && p[9] >= 1 && p[9] <= 96;
        case 0x7A: return n == 11 && p[8] == 2 && (p[9] == 1 || p[9] == 2) && p[10] >= 1 && p[10] <= 5;
        case 0x7C: return n == 12 && isAlarmTime(p + 7, 0x7C);
        default: return false;
      }
    case 0x8C: return n == 3 && p[0] == 0x71 && p[1] == 1 && p[2] <= 1;
    default: return false;
  }
}

inline size_t payloadOffset(const uint8_t* data, size_t len) {
  if (len < 3 || data[0] != 0xAA) return 0;
  if (data[2] == len - 3) return 3;
  if (len > 255 && (static_cast<size_t>(data[2] | (data[3] << 8)) == len - 4 ||
                    static_cast<size_t>((data[2] << 8) | data[3]) == len - 4)) return 4;
  return 0;
}

inline bool matchesReply(const Request& request, const uint8_t* data, size_t len) {
  const size_t start = payloadOffset(data, len);
  if (!start) return false;
  const uint8_t opcode = request.bytes[1];
  switch (opcode) {
    case 0x78: return data[1] == 0x79 && len > start && data[start] == request.bytes[3];
    case 0x7A: case 0x86: case 0x8A: return data[1] == opcode + 1;
    default: return data[1] == 0 && len >= start + 2 && data[start] == opcode;
  }
}
}
