#include "net/adb.hpp"

#include <Arduino.h>
#include <WiFi.h>

#include <Preferences.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "config.hpp"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/asn1.h"
#include "mbedtls/base64.h"
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "mbedtls/private/bignum.h"
extern "C" {
void mbedtls_mpi_init(mbedtls_mpi *X);
void mbedtls_mpi_free(mbedtls_mpi *X);
int mbedtls_mpi_set_bit(mbedtls_mpi *X, size_t pos, unsigned char val);
int mbedtls_mpi_mod_mpi(mbedtls_mpi *R, const mbedtls_mpi *A, const mbedtls_mpi *B);
int mbedtls_mpi_inv_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *N);
int mbedtls_mpi_sub_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B);
int mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B);
int mbedtls_mpi_write_binary_le(const mbedtls_mpi *X, unsigned char *buf, size_t buflen);
int mbedtls_asn1_get_mpi(unsigned char **p, const unsigned char *end, mbedtls_mpi *X);
}
#include "mbedtls/md.h"
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/pk.h"
#if __has_include("mbedtls/private/pk_private.h")
// Core 4.0.0's pk_private.h has no extern "C" guards; without this the
// mbedtls_pk_* declarations get C++ linkage and fail to link.
extern "C" {
#include "mbedtls/private/pk_private.h"
}
#endif
#if __has_include("mbedtls/rsa.h")
#include "mbedtls/rsa.h"
#elif __has_include("mbedtls/private/rsa.h")
#include "mbedtls/private/rsa.h"
#endif
#include "psa/crypto.h"
#include "net/adb_keys.hpp"

namespace irhub::adb {
namespace {

constexpr char TAG[] = "adb";
constexpr uint16_t kAdbPort = 5555;
constexpr uint32_t kProtocolVersion = 0x01000000U;
constexpr uint32_t kMaxPayload = 1024U;
constexpr uint32_t kReconnectMs = 5000U;
constexpr size_t kMaxInFlight = 8;
constexpr uint32_t kAuthWaitMs = 60000U;
constexpr uint32_t kAuthRetryDelayMs = 30000U;
constexpr uint32_t kConnectTimeoutMs = 3000U;
constexpr uint32_t kPacketTimeoutMs = 1000U;
constexpr size_t kShellTailLength = 64;
constexpr uint32_t kLocalId = 1U;
constexpr uint32_t kAuthToken = 1U;
constexpr uint32_t kAuthSignature = 2U;
constexpr uint32_t kAuthPublicKey = 3U;
constexpr uint32_t kCmdCnxn = 0x4e584e43U;
constexpr uint32_t kCmdAuth = 0x48545541U;
constexpr uint32_t kCmdOpen = 0x4e45504fU;
constexpr uint32_t kCmdOkay = 0x59414b4fU;
constexpr uint32_t kCmdWrte = 0x45545257U;
constexpr uint32_t kCmdClse = 0x45534c43U;
constexpr size_t kQueueLength = 24;
constexpr size_t kSendBatch = 4;
constexpr uint32_t kWriteRetries = 200;
constexpr uint32_t kWriteSelectTimeoutUs = 10000;
constexpr size_t kTaskStack = 4096;
constexpr UBaseType_t kTaskPriority = 2;
#ifdef IR_HUB_HAS_ADB_KEY_SECRET
constexpr const char* kAdbUser = adb_secret::kAdbKeyUser;
#else
constexpr const char* kAdbUser = " ir-hub@esp32";
#endif

struct Packet {
    uint32_t command = 0;
    uint32_t arg0 = 0;
    uint32_t arg1 = 0;
    const uint8_t* data = nullptr;
    size_t length = 0;
};

uint8_t s_packet_buffer[kMaxPayload] = {};

struct AdbItem {
    char key[32];
    uint32_t enqueued_us = 0;
};

QueueHandle_t s_queue = nullptr;
WiFiClient s_client;
mbedtls_pk_context s_key = {};
bool s_key_ready = false;
mbedtls_svc_key_id_t s_psa_key_id = MBEDTLS_SVC_KEY_ID_INIT;
bool s_signature_sent = false;
bool s_shell_ready = false;
char s_shell_tail[kShellTailLength + 1] = {};
size_t s_shell_tail_length = 0;
uint32_t s_sent_us[kQueueLength] = {};
size_t s_sent_head = 0;
size_t s_sent_tail = 0;
uint32_t s_remote_id = 0;
uint32_t s_last_packet_ms = 0;
uint32_t s_last_status_log_ms = 0;
std::atomic<bool> s_connected{false};
uint32_t s_reconnect_delay_ms = kReconnectMs;
uint32_t s_auth_wait_deadline_ms = 0;
std::atomic<bool> s_enabled{true};
char s_last_disconnect_reason[32] = "none";
AdbStats s_stats;

void disconnect(const char* reason);

void clear_sent_times() {
    s_sent_head = 0;
    s_sent_tail = 0;
}

size_t in_flight_count() {
    return (s_sent_tail + kQueueLength - s_sent_head) % kQueueLength;
}

void push_sent_time(uint32_t sent_us) {
    const size_t next = (s_sent_tail + 1) % kQueueLength;
    if (next == s_sent_head) {
        s_sent_head = (s_sent_head + 1) % kQueueLength;
    }
    s_sent_us[s_sent_tail] = sent_us;
    s_sent_tail = next;
}

uint32_t pop_sent_time() {
    if (s_sent_head == s_sent_tail) {
        return 0;
    }
    const uint32_t sent_us = s_sent_us[s_sent_head];
    s_sent_head = (s_sent_head + 1) % kQueueLength;
    return sent_us;
}

void write_le32(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value >> 16);
    out[3] = static_cast<uint8_t>(value >> 24);
}

uint32_t read_le32(const uint8_t* in) {
    return static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) | (static_cast<uint32_t>(in[3]) << 24);
}

uint32_t checksum(const uint8_t* data, size_t length) {
    uint32_t sum = 0;
    for (size_t i = 0; i < length; ++i) {
        sum += data[i];
    }
    return sum;
}

bool write_all(const uint8_t* data, size_t length) {
    size_t offset = 0;
    uint32_t retries = 0;
    while (offset < length) {
        if (!s_client.connected()) {
            ESP_LOGW(TAG, "write failed: disconnected at %u/%u", static_cast<unsigned>(offset),
                     static_cast<unsigned>(length));
            ++s_stats.write_fail;
            return false;
        }
        const int fd = s_client.fd();
        if (fd < 0) {
            ESP_LOGW(TAG, "write failed: bad fd at %u/%u", static_cast<unsigned>(offset),
                     static_cast<unsigned>(length));
            ++s_stats.write_fail;
            return false;
        }
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(fd, &write_set);
        struct timeval timeout = {};
        timeout.tv_usec = kWriteSelectTimeoutUs;
        const int ready = ::select(fd + 1, nullptr, &write_set, nullptr, &timeout);
        if (ready < 0 && errno != EINTR) {
            ESP_LOGW(TAG, "write failed: select fd=%d errno=%d", fd, errno);
            ++s_stats.write_fail;
            return false;
        }
        if (ready <= 0) {
            if (++retries > kWriteRetries) {
                ESP_LOGW(TAG, "write failed: select timeout fd=%d at %u/%u inflight=%u", fd,
                         static_cast<unsigned>(offset), static_cast<unsigned>(length),
                         static_cast<unsigned>(in_flight_count()));
                ++s_stats.timeouts;
                ++s_stats.write_fail;
                return false;
            }
            continue;
        }
        const int written = ::send(fd, data + offset, length - offset, MSG_DONTWAIT);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            retries = 0;
            continue;
        }
        if (written == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINPROGRESS)) {
            ESP_LOGW(TAG, "write failed: send fd=%d errno=%d at %u/%u", fd, errno,
                     static_cast<unsigned>(offset), static_cast<unsigned>(length));
            ++s_stats.write_fail;
            return false;
        }
        if (++retries > kWriteRetries) {
            ESP_LOGW(TAG, "write failed: send busy fd=%d errno=%d at %u/%u", fd, errno,
                     static_cast<unsigned>(offset), static_cast<unsigned>(length));
            ++s_stats.timeouts;
            ++s_stats.write_fail;
            return false;
        }
    }
    return true;
}

bool send_packet(uint32_t command, uint32_t arg0, uint32_t arg1, const uint8_t* data,
                 size_t length) {
    uint8_t header[24] = {};
    write_le32(header, command);
    write_le32(header + 4, arg0);
    write_le32(header + 8, arg1);
    write_le32(header + 12, static_cast<uint32_t>(length));
    write_le32(header + 16, checksum(data, length));
    write_le32(header + 20, command ^ 0xffffffffU);
    ESP_LOGI(TAG, "tx cmd=0x%08x arg0=%u arg1=%u len=%u inflight=%u q=%u",
             static_cast<unsigned>(command), static_cast<unsigned>(arg0),
             static_cast<unsigned>(arg1), static_cast<unsigned>(length),
             static_cast<unsigned>(in_flight_count()),
             static_cast<unsigned>(s_queue != nullptr ? uxQueueMessagesWaiting(s_queue) : 0));
    if (!write_all(header, sizeof(header))) {
        disconnect("write failed");
        return false;
    }
    if (length != 0 && !write_all(data, length)) {
        disconnect("write failed");
        return false;
    }
    ++s_stats.write_ok;
    return true;
}

bool read_packet(Packet& packet) {
    uint8_t header[24] = {};
    s_client.setTimeout(kPacketTimeoutMs);
    if (s_client.readBytes(header, sizeof(header)) != sizeof(header)) {
        return false;
    }

    packet.command = read_le32(header);
    packet.arg0 = read_le32(header + 4);
    packet.arg1 = read_le32(header + 8);
    const uint32_t length = read_le32(header + 12);
    const uint32_t expected_checksum = read_le32(header + 16);
    const uint32_t magic = read_le32(header + 20);
    if (magic != (packet.command ^ 0xffffffffU) || length > kMaxPayload) {
        return false;
    }

    packet.data = s_packet_buffer;
    packet.length = length;
    if (length > 0 && s_client.readBytes(s_packet_buffer, length) != length) {
        return false;
    }
    return checksum(packet.data, length) == expected_checksum;
}

bool ensure_key() {
    if (s_key_ready) {
        return true;
    }

    mbedtls_pk_init(&s_key);
    Preferences preferences;
    preferences.begin("adb", false);
    size_t stored_length = preferences.getBytesLength("rsa_der");
    std::vector<uint8_t> der(stored_length);
    if (stored_length > 0) {
        preferences.getBytes("rsa_der", der.data(), der.size());
    }
#ifdef IR_HUB_HAS_ADB_KEY_SECRET
    const bool needs_secret_key =
        stored_length != adb_secret::kAdbKeyDerLength ||
        std::memcmp(der.data(), adb_secret::kAdbKeyDer, adb_secret::kAdbKeyDerLength) != 0;
    if (needs_secret_key) {
        const size_t written = preferences.putBytes("rsa_der", adb_secret::kAdbKeyDer,
                                                    adb_secret::kAdbKeyDerLength);
        preferences.end();
        if (written != adb_secret::kAdbKeyDerLength) {
            ESP_LOGE(TAG, "cannot store pre-authorized ADB key");
            mbedtls_pk_free(&s_key);
            return false;
        }
        der.assign(adb_secret::kAdbKeyDer,
                   adb_secret::kAdbKeyDer + adb_secret::kAdbKeyDerLength);
        stored_length = adb_secret::kAdbKeyDerLength;
        preferences.begin("adb", false);
        ESP_LOGI(TAG, "ADB key replaced with pre-authorized key (%u bytes)",
                 static_cast<unsigned>(stored_length));
    }
#endif
    preferences.end();

    int result = 0;
    if (stored_length > 0) {
        result = mbedtls_pk_parse_key(&s_key, der.data(), der.size(), nullptr, 0);
        if (result == 0) {
            ESP_LOGI(TAG, "ADB key loaded from NVS (%u bytes)",
                     static_cast<unsigned>(stored_length));
        }
    } else {
        ESP_LOGI(TAG, "Generating ADB RSA key");
        const mbedtls_pk_info_t* info = mbedtls_pk_info_from_type(MBEDTLS_PK_RSA);
        if (info == nullptr) {
            result = -1;
        } else {
            result = mbedtls_pk_setup(&s_key, info);
        }
        if (result == 0) {
#if defined(MBEDTLS_RSA_C)
            psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attrs, PSA_KEY_TYPE_RSA_KEY_PAIR);
            psa_set_key_bits(&attrs, 2048);
            psa_set_key_algorithm(&attrs, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_1));
            psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
            mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
            psa_status_t st = psa_generate_key(&attrs, &key_id);
            if (st == PSA_SUCCESS) {
                uint8_t der[2048] = {};
                size_t der_len = 0;
                st = psa_export_key(key_id, der, sizeof(der), &der_len);
                if (st == PSA_SUCCESS) {
                    result = mbedtls_pk_parse_key(&s_key, der, der_len, nullptr, 0);
                } else {
                    result = -1;
                }
                psa_destroy_key(key_id);
            } else {
                result = -1;
            }
            psa_reset_key_attributes(&attrs);
#else
            result = -1;
#endif
        }
        if (result == 0) {
            uint8_t buffer[2048] = {};
            const int der_length = mbedtls_pk_write_key_der(&s_key, buffer, sizeof(buffer));
            if (der_length <= 0) {
                result = -1;
            } else {
                preferences.begin("adb", false);
                const size_t written =
                    preferences.putBytes("rsa_der", buffer + sizeof(buffer) - der_length,
                                         static_cast<size_t>(der_length));
                preferences.end();
                if (written != static_cast<size_t>(der_length)) {
                    result = -1;
                } else {
                    ESP_LOGI(TAG, "ADB key generated and stored (%d bytes)", der_length);
                }
            }
        }
    }

    if (result != 0) {
        ESP_LOGE(TAG, "ADB key failure: -0x%04x", static_cast<unsigned>(-result));
        mbedtls_pk_free(&s_key);
        return false;
    }

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_status_t status = mbedtls_pk_get_psa_attributes(&s_key, PSA_KEY_USAGE_SIGN_HASH, &attributes);
    if (status == PSA_SUCCESS) {
        psa_set_key_algorithm(&attributes, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_1));
        status = mbedtls_pk_import_into_psa(&s_key, &attributes, &s_psa_key_id);
    }
    psa_reset_key_attributes(&attributes);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ADB PSA key import failed: -0x%04x",
                 static_cast<unsigned>(-static_cast<int>(status)));
        mbedtls_pk_free(&s_key);
        s_psa_key_id = MBEDTLS_SVC_KEY_ID_INIT;
        return false;
    }

    s_key_ready = true;
    ESP_LOGI(TAG, "RSA key ready");
    return true;
}

bool sign_token(const uint8_t* token, size_t length, std::vector<uint8_t>& signature) {
    if (length != 20) {
        return false;
    }
    const uint32_t free_heap = esp_get_free_heap_size();
    const uint32_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_heap < 12000 || free_internal < 12000) {
        ESP_LOGW(TAG, "low heap for auth sign heap=%u internal=%u",
                 static_cast<unsigned>(free_heap),
                 static_cast<unsigned>(free_internal));
        return false;
    }
    static uint8_t sig_buf[256];
    size_t signature_length = 0;
    if (!mbedtls_svc_key_id_is_null(s_psa_key_id)) {
        const psa_status_t status = psa_sign_hash(s_psa_key_id, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_1),
                                                  token, length, sig_buf, sizeof(sig_buf),
                                                  &signature_length);
        if (status == PSA_SUCCESS) {
            signature.assign(sig_buf, sig_buf + signature_length);
            return true;
        }
        ESP_LOGW(TAG, "PSA sign failed: -0x%04x heap=%u internal=%u; trying pk_sign",
                 static_cast<unsigned>(-static_cast<int>(status)),
                 static_cast<unsigned>(esp_get_free_heap_size()),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    }
    const int ret = mbedtls_pk_sign(&s_key, MBEDTLS_MD_SHA1, token, length, sig_buf, sizeof(sig_buf),
                                    &signature_length);
    if (ret != 0) {
        ESP_LOGE(TAG, "token signing failed: -0x%04x heap=%u internal=%u",
                 static_cast<unsigned>(-ret),
                 static_cast<unsigned>(esp_get_free_heap_size()),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        return false;
    }
    signature.assign(sig_buf, sig_buf + signature_length);
    return true;
}

std::string base64(const uint8_t* data, size_t length) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((length + 2) / 3) * 4);
    for (size_t i = 0; i < length; i += 3) {
        const uint32_t chunk = (static_cast<uint32_t>(data[i]) << 16) |
                               ((i + 1 < length ? static_cast<uint32_t>(data[i + 1]) : 0) << 8) |
                               (i + 2 < length ? static_cast<uint32_t>(data[i + 2]) : 0);
        out.push_back(kAlphabet[(chunk >> 18) & 0x3f]);
        out.push_back(kAlphabet[(chunk >> 12) & 0x3f]);
        out.push_back(i + 1 < length ? kAlphabet[(chunk >> 6) & 0x3f] : '=');
        out.push_back(i + 2 < length ? kAlphabet[chunk & 0x3f] : '=');
    }
    return out;
}

bool public_key(std::string& out) {
    uint8_t pk_der[512] = {};
    const int pk_len = mbedtls_pk_write_pubkey_der(&s_key, pk_der, sizeof(pk_der));
    if (pk_len <= 0) {
        return false;
    }
    const uint8_t* pk_start = pk_der + sizeof(pk_der) - pk_len;

    mbedtls_pk_context pk = {};
    mbedtls_pk_init(&pk);
    if (mbedtls_pk_parse_public_key(&pk, pk_start, static_cast<size_t>(pk_len)) != 0) {
        mbedtls_pk_free(&pk);
        return false;
    }
    mbedtls_mpi n = {};
    mbedtls_mpi e = {};
    mbedtls_mpi r32 = {};
    mbedtls_mpi n_mod = {};
    mbedtls_mpi inverse = {};
    mbedtls_mpi n0inv_value = {};
    mbedtls_mpi rr = {};
    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&e);
    mbedtls_mpi_init(&r32);
    mbedtls_mpi_init(&n_mod);
    mbedtls_mpi_init(&inverse);
    mbedtls_mpi_init(&n0inv_value);
    mbedtls_mpi_init(&rr);

    bool ok = false;
    uint8_t key_buf[1024] = {};
    unsigned char* p = key_buf;
    const int key_len = mbedtls_pk_write_pubkey_der(&pk, key_buf, sizeof(key_buf));
    if (key_len > 0) {
        p = key_buf + sizeof(key_buf) - key_len;
        size_t pos = 0;
        if (mbedtls_asn1_get_tag(&p, key_buf + sizeof(key_buf), &pos, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) == 0) {
            unsigned char* seq_end = p + pos;
            if (mbedtls_asn1_get_tag(&p, seq_end, &pos, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) == 0) {
                p += pos; // skip AlgorithmIdentifier
            }
            if (mbedtls_asn1_get_tag(&p, seq_end, &pos, MBEDTLS_ASN1_BIT_STRING) == 0) {
                if (pos > 0) { ++p; --pos; } // skip unused-bits
                unsigned char* rsa_end = p + pos;
                if (mbedtls_asn1_get_tag(&p, rsa_end, &pos, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) == 0) {
                    rsa_end = p + pos;
                    ok = mbedtls_asn1_get_mpi(&p, rsa_end, &n) == 0 && mbedtls_asn1_get_mpi(&p, rsa_end, &e) == 0;
                }
            }
        }
    }
    uint8_t blob[524] = {};
    if (ok) {
        write_le32(blob, 64);
        ok = mbedtls_mpi_set_bit(&r32, 32, 1) == 0 &&
             mbedtls_mpi_mod_mpi(&n_mod, &n, &r32) == 0 &&
             mbedtls_mpi_inv_mod(&inverse, &n_mod, &r32) == 0 &&
             mbedtls_mpi_sub_mpi(&n0inv_value, &r32, &inverse) == 0 &&
             mbedtls_mpi_write_binary_le(&n0inv_value, blob + 4, 4) == 0 &&
             mbedtls_mpi_write_binary_le(&n, blob + 8, 256) == 0 &&
             mbedtls_mpi_set_bit(&rr, 2048, 1) == 0 &&
             mbedtls_mpi_mul_mpi(&rr, &rr, &rr) == 0 &&
             mbedtls_mpi_mod_mpi(&rr, &rr, &n) == 0 &&
             mbedtls_mpi_write_binary_le(&rr, blob + 264, 256) == 0 &&
             mbedtls_mpi_write_binary_le(&e, blob + 520, 4) == 0;
    }
    if (ok) {
        out = base64(blob, sizeof(blob));
        out += kAdbUser;
    }

    mbedtls_mpi_free(&n);
    mbedtls_mpi_free(&e);
    mbedtls_mpi_free(&r32);
    mbedtls_mpi_free(&n_mod);
    mbedtls_mpi_free(&inverse);
    mbedtls_mpi_free(&n0inv_value);
    mbedtls_mpi_free(&rr);
    mbedtls_pk_free(&pk);
    return ok;
}

void reset_shell_output() {
    s_shell_tail_length = 0;
    s_shell_tail[0] = '\0';
}

void observe_shell_output(const Packet& packet) {
    if (packet.length == 0) {
        return;
    }
    char combined[kShellTailLength + 128] = {};
    size_t length = 0;
    if (s_shell_tail_length > 0) {
        std::memcpy(combined, s_shell_tail, s_shell_tail_length);
        length = s_shell_tail_length;
    }
    const size_t available = sizeof(combined) - length - 1;
    const size_t received = packet.length < available ? packet.length : available;
    std::memcpy(combined + length, packet.data, received);
    length += received;
    combined[length] = '\0';

    const size_t tail_length = length < kShellTailLength ? length : kShellTailLength;
    std::memcpy(s_shell_tail, combined + length - tail_length, tail_length);
    s_shell_tail[tail_length] = '\0';
    s_shell_tail_length = tail_length;
}

void disconnect(const char* reason) {
    ESP_LOGI(TAG, "disconnected: %s heap=%u internal=%u min=%u inflight=%u", reason,
             static_cast<unsigned>(esp_get_free_heap_size()),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(ESP.getMinFreeHeap()),
             static_cast<unsigned>(in_flight_count()));
    std::strncpy(s_last_disconnect_reason, reason != nullptr ? reason : "unknown",
                 sizeof(s_last_disconnect_reason) - 1);
    s_last_disconnect_reason[sizeof(s_last_disconnect_reason) - 1] = '\0';
    s_connected.store(false);
    s_shell_ready = false;
    clear_sent_times();
    reset_shell_output();
    s_signature_sent = false;
    s_remote_id = 0;
    s_last_packet_ms = 0;
    s_auth_wait_deadline_ms = 0;
    s_client.stop();

    AdbItem item = {};
    while (xQueueReceive(s_queue, &item, 0) == pdTRUE) {
    }
}

bool connect_and_handshake() {
    ++s_stats.connect_attempts;
    const uint32_t free_heap = esp_get_free_heap_size();
    const uint32_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_heap < 16000 || free_internal < 16000) {
        ESP_LOGW(TAG, "skip connect, low heap=%u internal=%u",
                 static_cast<unsigned>(free_heap),
                 static_cast<unsigned>(free_internal));
        ++s_stats.connect_failures;
        return false;
    }
    if (!ensure_key()) {
        ++s_stats.connect_failures;
        return false;
    }

    IPAddress address;
    if (!WiFi.hostByName(config::kFireTvHost, address)) {
        ESP_LOGW(TAG, "cannot resolve %s", config::kFireTvHost);
        ++s_stats.connect_failures;
        return false;
    }

    ESP_LOGI(TAG, "connecting to %s:%u heap=%u internal=%u min=%u", config::kFireTvHost, kAdbPort,
             static_cast<unsigned>(esp_get_free_heap_size()),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(ESP.getMinFreeHeap()));
    s_client.setTimeout(kConnectTimeoutMs);
    if (!s_client.connect(address, kAdbPort, kConnectTimeoutMs)) {
        ESP_LOGW(TAG, "connect to %s:%u failed", config::kFireTvHost, kAdbPort);
        ++s_stats.connect_failures;
        s_client.stop();
        return false;
    }
    s_client.setNoDelay(true);

    static constexpr char kHost[] = "host::";
    if (!send_packet(kCmdCnxn, kProtocolVersion, kMaxPayload,
                     reinterpret_cast<const uint8_t*>(kHost), sizeof(kHost))) {
        return false;
    }

    s_signature_sent = false;
    s_shell_ready = false;
    clear_sent_times();
    reset_shell_output();
    s_remote_id = 0;
    s_last_packet_ms = millis();
    return true;
}

bool handle_auth(const Packet& packet) {
    ESP_LOGD(TAG, "AUTH packet type=%u bytes=%u", static_cast<unsigned>(packet.arg0),
             static_cast<unsigned>(packet.length));
    if (packet.arg0 != kAuthToken || packet.length < 16) {
        return true;
    }
    if (!s_signature_sent) {
        std::vector<uint8_t> signature;
        if (!sign_token(packet.data, packet.length, signature)) {
            return false;
        }
        s_signature_sent = true;
        const bool sent = send_packet(kCmdAuth, kAuthSignature, 0, signature.data(),
                                      signature.size());
        ESP_LOGD(TAG, "signature sent=%d bytes=%u", sent ? 1 : 0,
                 static_cast<unsigned>(signature.size()));
        return sent;
    }

    std::string key;
    if (!public_key(key)) {
        return false;
    }
    key.push_back('\0');
    const bool sent = send_packet(kCmdAuth, kAuthPublicKey, 0,
                                  reinterpret_cast<const uint8_t*>(key.data()), key.size());
    ESP_LOGI(TAG,
             "public key sent=%d bytes=%u auth wait=%u ms auth backoff=%u ms", sent ? 1 : 0,
             static_cast<unsigned>(key.size()), static_cast<unsigned>(kAuthWaitMs),
             static_cast<unsigned>(kAuthRetryDelayMs));
    s_auth_wait_deadline_ms = millis() + kAuthWaitMs;
    s_reconnect_delay_ms = kAuthRetryDelayMs;
    return sent;
}

bool open_shell() {
    static constexpr char kService[] = "shell:";
    return send_packet(kCmdOpen, kLocalId, 0, reinterpret_cast<const uint8_t*>(kService),
                       sizeof(kService));
}

void send_queued_commands() {
    AdbItem item = {};
    size_t sent = 0;
    static uint32_t last_pause_log_ms = 0;
    while (s_shell_ready && sent < kSendBatch && in_flight_count() < kMaxInFlight) {
        const uint32_t free_heap = esp_get_free_heap_size();
        const uint32_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        if (free_heap < 6000 || free_internal < 8000) {
            const uint32_t now_ms = millis();
            if (static_cast<uint32_t>(now_ms - last_pause_log_ms) >= 5000) {
                last_pause_log_ms = now_ms;
                ESP_LOGW(TAG, "pause send, low heap=%u internal=%u largest=%u inflight=%u q=%u",
                         static_cast<unsigned>(free_heap),
                         static_cast<unsigned>(free_internal),
                         static_cast<unsigned>(largest),
                         static_cast<unsigned>(in_flight_count()),
                         static_cast<unsigned>(s_queue != nullptr ? uxQueueMessagesWaiting(s_queue) : 0));
            }
            break;
        }
        if (xQueueReceive(s_queue, &item, 0) != pdTRUE) {
            break;
        }
        char command[256] = {};
        if (!build_shell_command(item.key, command, sizeof(command))) {
            ESP_LOGW(TAG, "invalid command '%s'", item.key);
            continue;
        }
        if (item.enqueued_us != 0) {
            s_stats.queue_wait.add(micros() - item.enqueued_us);
        }
        const size_t length = std::strlen(command);
        if (!send_packet(kCmdWrte, kLocalId, s_remote_id,
                         reinterpret_cast<const uint8_t*>(command), length)) {
            return;
        }
        push_sent_time(micros());
        ++sent;
        ESP_LOGD(TAG, "shell: %s", command);
    }
}

void adb_task(void*) {
    uint32_t next_attempt_ms = 0;
    while (true) {
      try {
        if (!s_enabled.load()) {
            s_connected.store(s_shell_ready && s_client.connected());
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (WiFi.status() != WL_CONNECTED) {
            if (s_client.connected()) {
                disconnect("wifi down");
            }
            vTaskDelay(pdMS_TO_TICKS(kReconnectMs));
            continue;
        }
        if (s_client.connected()) {
            if (static_cast<int32_t>(millis() - s_last_status_log_ms) >= 5000) {
                s_last_status_log_ms = millis();
                ESP_LOGI(TAG, "status conn=%d shell=%d inflight=%u q=%u heap=%u int=%u largest=%u min=%u wr_ok=%u wr_fail=%u ok=%u wrte=%u clse=%u drop=%u last=%s",
                         s_connected.load() ? 1 : 0, s_shell_ready ? 1 : 0,
                         static_cast<unsigned>(in_flight_count()),
                         static_cast<unsigned>(s_queue != nullptr ? uxQueueMessagesWaiting(s_queue) : 0),
                         static_cast<unsigned>(esp_get_free_heap_size()),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
                         static_cast<unsigned>(ESP.getMinFreeHeap()),
                         static_cast<unsigned>(s_stats.write_ok),
                         static_cast<unsigned>(s_stats.write_fail),
                         static_cast<unsigned>(s_stats.okay_recv),
                         static_cast<unsigned>(s_stats.wrte_recv),
                         static_cast<unsigned>(s_stats.clse_recv),
                         static_cast<unsigned>(s_stats.dropped),
                         s_last_disconnect_reason);
            }
            if (s_auth_wait_deadline_ms != 0 &&
                static_cast<int32_t>(millis() - s_auth_wait_deadline_ms) >= 0) {
                disconnect("auth wait expired");
                continue;
            }
            if (s_last_packet_ms != 0 &&
                static_cast<int32_t>(millis() - s_last_packet_ms) > 300000) {
                disconnect("auth timeout");
                continue;
            }
            send_queued_commands();
            if (!s_client.connected()) {
                disconnect("connection closed");
                continue;
            }
            if (s_client.available() < 24) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            Packet packet;
            if (!read_packet(packet)) {
                if (!s_client.connected()) {
                    disconnect("connection closed");
                }
                send_queued_commands();
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            s_last_packet_ms = millis();
            ++s_stats.packets_read;
            ESP_LOGI(TAG, "rx cmd=0x%08x arg0=%u arg1=%u len=%u inflight=%u q=%u",
                     static_cast<unsigned>(packet.command), static_cast<unsigned>(packet.arg0),
                     static_cast<unsigned>(packet.arg1), static_cast<unsigned>(packet.length),
                     static_cast<unsigned>(in_flight_count()),
                     static_cast<unsigned>(s_queue != nullptr ? uxQueueMessagesWaiting(s_queue) : 0));

            switch (packet.command) {
                case kCmdAuth:
                    ++s_stats.auth_recv;
                    if (!handle_auth(packet)) {
                        disconnect("authentication failed");
                    }
                    break;
                case kCmdCnxn:
                    ++s_stats.cnxn_recv;
                    s_auth_wait_deadline_ms = 0;
                    // The 300 s no-packet guard is only for the auth phase. ADB
                    // sends nothing on an idle shell, so keeping it armed here
                    // drops an otherwise healthy connection every 5 minutes.
                    s_last_packet_ms = 0;
                    s_reconnect_delay_ms = kReconnectMs;
                    ESP_LOGI(TAG, "ADB connected");
                    if (!open_shell()) {
                        disconnect("shell open failed");
                    }
                    break;
                case kCmdOkay:
                    ++s_stats.okay_recv;
                    if (!s_shell_ready && packet.arg1 == kLocalId) {
                        s_remote_id = packet.arg0;
                        s_shell_ready = true;
                        s_connected.store(true);
                        clear_sent_times();
                        reset_shell_output();
                        ESP_LOGI(TAG, "shell ready");
                    } else if (s_shell_ready && packet.arg1 == kLocalId) {
                        const uint32_t sent_us = pop_sent_time();
                        if (sent_us != 0) {
                            s_stats.round_trip.add(micros() - sent_us);
                        }
                    }
                    break;
                case kCmdWrte:
                    ++s_stats.wrte_recv;
                    send_packet(kCmdOkay, kLocalId, s_remote_id, nullptr, 0);
                    observe_shell_output(packet);
                    break;
                case kCmdClse:
                    ++s_stats.clse_recv;
                    disconnect("shell closed");
                    break;
                default:
                    ESP_LOGW(TAG, "unexpected packet 0x%08x", static_cast<unsigned>(packet.command));
                    break;
            }
            send_queued_commands();
            continue;
        }

        if (s_connected.load() || s_shell_ready) {
            disconnect("link lost");
        }
        if (static_cast<int32_t>(millis() - next_attempt_ms) >= 0) {
            next_attempt_ms = millis() + s_reconnect_delay_ms;
            if (!connect_and_handshake()) {
                s_client.stop();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
      } catch (...) {
        ESP_LOGE(TAG, "adb task exception; reconnecting");
        disconnect("exception");
        vTaskDelay(pdMS_TO_TICKS(50));
      }
    }
}

}  // namespace

esp_err_t init() {
    if (s_queue != nullptr) {
        return ESP_OK;
    }
    s_queue = xQueueCreate(kQueueLength, sizeof(AdbItem));
    if (s_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    return ensure_key() ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t start() {
    if (s_queue == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const BaseType_t result = xTaskCreatePinnedToCore(adb_task, "adb", kTaskStack, nullptr, kTaskPriority, nullptr, config::kAppCore);
    return result == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

bool submit(const char* command) {
    if (s_queue == nullptr || command == nullptr || !s_connected.load()) {
        ++s_stats.dropped;
        return false;
    }
    const uint32_t free_heap = esp_get_free_heap_size();
    const uint32_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    const size_t queued = uxQueueMessagesWaiting(s_queue);
    if (free_heap < 8000 || free_internal < 10000 || queued >= (kQueueLength - 4) || in_flight_count() >= kMaxInFlight) {
        ++s_stats.dropped;
        ESP_LOGW(TAG, "drop %s: heap=%u internal=%u largest=%u q=%u inflight=%u", command,
                 static_cast<unsigned>(free_heap),
                 static_cast<unsigned>(free_internal),
                 static_cast<unsigned>(largest),
                 static_cast<unsigned>(queued),
                 static_cast<unsigned>(in_flight_count()));
        return false;
    }
    AdbItem item = {};
    item.enqueued_us = micros();
    std::strncpy(item.key, command, sizeof(item.key) - 1);
    if (xQueueSend(s_queue, &item, pdMS_TO_TICKS(10)) != pdTRUE) {
        ++s_stats.dropped;
        return false;
    }
    return true;
}

const AdbStats& stats() {
    return s_stats;
}

void set_enabled(bool enabled) {
    s_enabled.store(enabled);
    if (!enabled) {
        s_connected.store(false);
    } else {
        s_connected.store(s_shell_ready && s_client.connected());
    }
}

bool enabled() {
    return s_enabled.load();
}

bool connected() {
    return s_connected.load();
}

void format_status(char* out, size_t out_size) {
    if (out == nullptr || out_size == 0) {
        return;
    }
    std::snprintf(out, out_size,
                  "adb conn=%d shell=%d enabled=%d inflight=%u q=%u heap=%u int=%u min=%u wr_ok=%u wr_fail=%u ok=%u wrte=%u clse=%u drop=%u tout=%u ca=%u cf=%u last=%s\n",
                  s_connected.load() ? 1 : 0, s_shell_ready ? 1 : 0, s_enabled.load() ? 1 : 0,
                  static_cast<unsigned>(in_flight_count()),
                  static_cast<unsigned>(s_queue != nullptr ? uxQueueMessagesWaiting(s_queue) : 0),
                  static_cast<unsigned>(esp_get_free_heap_size()),
                  static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                  static_cast<unsigned>(ESP.getMinFreeHeap()),
                  static_cast<unsigned>(s_stats.write_ok),
                  static_cast<unsigned>(s_stats.write_fail),
                  static_cast<unsigned>(s_stats.okay_recv),
                  static_cast<unsigned>(s_stats.wrte_recv),
                  static_cast<unsigned>(s_stats.clse_recv),
                  static_cast<unsigned>(s_stats.dropped),
                  static_cast<unsigned>(s_stats.timeouts),
                  static_cast<unsigned>(s_stats.connect_attempts),
                  static_cast<unsigned>(s_stats.connect_failures),
                  s_last_disconnect_reason);
}

bool public_key_line(std::string& out) {
    if (!ensure_key()) {
        return false;
    }
    return public_key(out);
}

std::string public_key_fingerprint() {
    std::string key;
    if (!public_key_line(key)) {
        return {};
    }
    const size_t split = key.find(' ');
    const std::string encoded = key.substr(0, split);
    std::vector<uint8_t> decoded(encoded.size());
    size_t decoded_length = 0;
    if (mbedtls_base64_decode(decoded.data(), decoded.size(), &decoded_length,
                              reinterpret_cast<const unsigned char*>(encoded.data()),
                              encoded.size()) != 0) {
        return {};
    }
    unsigned char digest[16] = {};
    size_t digest_length = 0;
    const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
    if (md_info == nullptr ||
        mbedtls_md(md_info, decoded.data(), decoded_length, digest) != 0) {
        return {};
    }
    (void)digest_length;
    char text[48] = {};
    for (size_t i = 0; i < sizeof(digest); ++i) {
        std::snprintf(text + i * 3, i + 1 == sizeof(digest) ? 3 : 4, "%02X%s", digest[i],
                      i + 1 == sizeof(digest) ? "" : ":");
    }
    return text;
}

}  // namespace irhub::adb
