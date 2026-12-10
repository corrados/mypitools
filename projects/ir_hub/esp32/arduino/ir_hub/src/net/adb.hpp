#pragma once

#include <cstddef>
#include <string>

#include "diag/latency.hpp"
#include "esp_err.h"

namespace irhub::adb {

struct AdbStats {
    diag::Latency queue_wait;
    diag::Latency round_trip;
    uint32_t dropped = 0;
    uint32_t timeouts = 0;
    uint32_t write_ok = 0;
    uint32_t write_fail = 0;
    uint32_t packets_read = 0;
    uint32_t okay_recv = 0;
    uint32_t wrte_recv = 0;
    uint32_t clse_recv = 0;
    uint32_t auth_recv = 0;
    uint32_t cnxn_recv = 0;
    uint32_t connect_attempts = 0;
    uint32_t connect_failures = 0;
};

esp_err_t init();
esp_err_t start();
bool submit(const char* command);
const AdbStats& stats();
bool connected();
void set_enabled(bool enabled);
bool enabled();
bool public_key_line(std::string& out);
std::string public_key_fingerprint();
void format_status(char* out, size_t out_size);

}  // namespace irhub::adb
