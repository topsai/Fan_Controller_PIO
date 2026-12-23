#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <esp_now.h>

#if __has_include("radio_keys_local.h")
#include "radio_keys_local.h"
#include <mbedtls/md.h>

inline bool configureRadioPeer(esp_now_peer_info_t &peer, bool s3) {
  static_assert(sizeof(radio_keys::pmk) == 16 &&
                sizeof(radio_keys::c3Lmk) == sizeof(peer.lmk) &&
                sizeof(radio_keys::s3Lmk) == sizeof(peer.lmk), "Invalid ESP-NOW key size");
  if (esp_now_set_pmk(radio_keys::pmk) != ESP_OK) return false;
  memcpy(peer.lmk, s3 ? radio_keys::s3Lmk : radio_keys::c3Lmk, sizeof(peer.lmk));
  peer.encrypt = true;
  return true;
}

namespace radio_keys {
template <typename Packet>
inline bool authenticate(const Packet &p, bool s3, uint8_t (&digest)[32]) {
  static_assert(sizeof(p.tag) == 16 && offsetof(Packet, tag) == sizeof(Packet) - 16,
                "V3 must end with a 16-byte tag");
  static_assert(sizeof(c3Mac) == 32 && sizeof(s3Mac) == 32, "Invalid HMAC key size");
  const auto *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  return md && mbedtls_md_hmac(md, s3 ? s3Mac : c3Mac, sizeof(c3Mac),
                               reinterpret_cast<const uint8_t *>(&p),
                               sizeof(Packet) - 16, digest) == 0;
}
}

template <typename Packet>
inline bool radioSign(Packet &p, bool s3) {
  uint8_t digest[32];
  if (!radio_keys::authenticate(p, s3, digest)) {
    memset(p.tag, 0, sizeof(p.tag));
    return false;
  }
  memcpy(p.tag, digest, sizeof(p.tag));
  return true;
}

template <typename Packet>
inline bool radioVerify(const Packet &p, bool s3) {
  uint8_t digest[32];
  if (!radio_keys::authenticate(p, s3, digest)) return false;
  // Compare the entire tag without early exits.
  volatile uint8_t diff = 0;
  for (size_t i = 0; i < sizeof(p.tag); ++i) {
    diff = static_cast<uint8_t>(diff | (p.tag[i] ^ digest[i]));
  }
  return diff == 0;
}
#else
inline bool configureRadioPeer(esp_now_peer_info_t &, bool) { return false; }

template <typename Packet>
inline bool radioSign(Packet &, bool) { return false; }

template <typename Packet>
inline bool radioVerify(const Packet &, bool) { return false; }
#endif
