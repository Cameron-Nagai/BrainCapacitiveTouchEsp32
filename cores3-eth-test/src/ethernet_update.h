#pragma once
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <bootloader_random.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

static const char UPDATE_PUBLIC_KEY[] = R"KEY(-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAzVvvEtmOQn5sLRZSkC2C
0ujt7C3HYC5b9Lf9yDQ5oixvCDes7ap371BKulhtxzgJoyGNa/vy7p8DEIya92Uv
Sjh3xrvApLSnZhEULmswSch8Ds1n1b97oE4Wy8KHNNF9vpnqxlPgHSmhj6hS7AEQ
LxpBaUdQGeM47SAH7afOnFblvzFa0sU+re/Qo8GBaruZqyq0exL/7QKPBmhnqHaT
KLIeJCXfzk/ExmdUyYgDSdk6JxY5HB3ksG5IA9E4A+oIFOwwngWy1SVsCpoVCKl0
Qy25s18nFZ0eoDY6hagkXEVhM1X9PGiYNAz9tenCeNS/o1hXZow1yPwz4jvVci21
pQIDAQAB
-----END PUBLIC KEY-----
)KEY";

#if defined(TOUCH_CAP1203)
static constexpr uint8_t UPDATE_VARIANT = 1;
#else
static constexpr uint8_t UPDATE_VARIANT = 0;
#endif

static EthernetServer updateServer(9002);
static EthernetClient updateClient;
static uint8_t updateHeader[330];
static uint8_t updateNonce[32];
static size_t updateHave = 0;
static uint32_t updateRemaining = 0;
static unsigned long updateLastMs = 0, updateStartMs = 0, updatePollMs = 0;
static bool updateConnected = false, updateWriting = false;
static mbedtls_sha256_context updateSha;

static void closeUpdate(const char *result)
{
    if (updateWriting) {
        Update.abort();
        mbedtls_sha256_free(&updateSha);
    }
    updateClient.println(result);
    updateClient.stop();
    updateConnected = updateWriting = false;
    Serial.printf("Ethernet update: %s\n", result);
}

static bool authorizeUpdate()
{
    uint8_t hash[32];
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    bool valid = memcmp(updateHeader, "BBU1", 4) == 0 &&
                 updateHeader[4] == NODE_ID && updateHeader[5] == UPDATE_VARIANT &&
                 memcmp(updateHeader + 42, updateNonce, 32) == 0;
    uint32_t size = ((uint32_t)updateHeader[6] << 24) |
                    ((uint32_t)updateHeader[7] << 16) |
                    ((uint32_t)updateHeader[8] << 8) | updateHeader[9];
    const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
    valid = valid && partition && size > 0 && size <= partition->size;
    valid = valid && mbedtls_sha256_ret(updateHeader, 74, hash, 0) == 0 &&
            mbedtls_pk_parse_public_key(&key, (const unsigned char *)UPDATE_PUBLIC_KEY,
                                        sizeof(UPDATE_PUBLIC_KEY)) == 0 &&
            mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                              updateHeader + 74, 256) == 0;
    mbedtls_pk_free(&key);
    if (!valid || !Update.begin(size)) return false;
    updateRemaining = size;
    updateWriting = true;
    mbedtls_sha256_init(&updateSha);
    if (mbedtls_sha256_starts_ret(&updateSha, 0) != 0) return false;
    updateClient.println("READY");
    Serial.printf("Authenticated Ethernet update: %lu bytes\n", (unsigned long)size);
    return true;
}

static bool serviceUpdate()
{
    unsigned long now = millis();
    if (!updateConnected) {
        if (now - updatePollMs < 10) return false;
        updatePollMs = now;
        updateClient = updateServer.accept();
        if (!updateClient) return false;
        updateConnected = true;
        updateHave = 0;
        updateStartMs = updateLastMs = now;
        bootloader_random_enable();
        esp_fill_random(updateNonce, sizeof(updateNonce));
        bootloader_random_disable();
        uint8_t greeting[38] = {'B', 'B', 'U', '1', NODE_ID, UPDATE_VARIANT};
        memcpy(greeting + 6, updateNonce, 32);
        updateClient.write(greeting, sizeof(greeting));
    }
    if (now - updateLastMs > 10000 || now - updateStartMs > 120000 ||
        (!updateClient.connected() && !updateClient.available())) {
        closeUpdate("ERR timeout/disconnected");
        return false;
    }
    int available = updateClient.available();
    if (available <= 0) return updateWriting;
    if (!updateWriting) {
        size_t count = min((size_t)available, sizeof(updateHeader) - updateHave);
        int got = updateClient.read(updateHeader + updateHave, count);
        if (got <= 0) return false;
        updateHave += got;
        updateLastMs = now;
        if (updateHave == sizeof(updateHeader) && !authorizeUpdate())
            closeUpdate("ERR authorization/image size");
        return updateWriting;
    }
    uint8_t chunk[1024];
    size_t count = min((size_t)available, min(sizeof(chunk), (size_t)updateRemaining));
    int got = updateClient.read(chunk, count);
    if (got <= 0) return true;
    updateLastMs = now;
    if (mbedtls_sha256_update_ret(&updateSha, chunk, got) != 0 ||
        Update.write(chunk, got) != (size_t)got) {
        closeUpdate("ERR flash write");
        return false;
    }
    updateRemaining -= got;
    if (updateRemaining == 0) {
        uint8_t hash[32];
        bool valid = mbedtls_sha256_finish_ret(&updateSha, hash) == 0 &&
                     memcmp(hash, updateHeader + 10, 32) == 0;
        if (!valid) {
            closeUpdate("ERR image hash");
            return false;
        }
        if (!Update.end()) {
            closeUpdate("ERR image validation");
            return false;
        }
        mbedtls_sha256_free(&updateSha);
        updateWriting = false;
        closeUpdate("OK rebooting");
        delay(100);
        ESP.restart();
    }
    return true;
}
