#ifndef CN_CLIENT_DEVICES_H
#define CN_CLIENT_DEVICES_H
#include "../shared/device.h"
#include <wincrypt.h>
#define CN_SAVED_MAX 64
#define CN_REG_PATH L"Software\\CapillaryNetwork\\Devices"
// Authenticated Mac profiles, protected at rest by Windows DPAPI.
typedef struct {
    uint8_t key[32], id[32];
    char ip[64];
    wchar_t name[128];
    uint32_t compatibility;
} SavedMac;

static SavedMac saved[CN_SAVED_MAX];
static int savedCount;
static int valid_saved(SavedMac *d) {
    uint8_t id[32];
    struct in_addr ip;
    return memchr(d->ip, 0, sizeof(d->ip)) && wmemchr(d->name, 0, 128) &&
        inet_pton(AF_INET, d->ip, &ip) == 1 && cn_device_id(d->key, id) && cn_equal(id, d->id, 32);
}

static void load_saved(void) {
    cn_zero(saved, sizeof(saved));
    savedCount = 0;
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, CN_REG_PATH, 0, KEY_QUERY_VALUE, &root) != ERROR_SUCCESS) return;
    for (DWORD i = 0; savedCount < CN_SAVED_MAX; i++) {
        wchar_t value[65];
        DWORD chars = 65, type = 0, bytes = 4096;
        uint8_t cipher[4096];
        LONG rc = RegEnumValueW(root, i, value, &chars, NULL, &type, cipher, &bytes);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS || type != REG_BINARY) continue;
        DATA_BLOB input = {bytes, cipher}, output = {0};
        if (CryptUnprotectData(&input, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &output)) {
            if (output.cbData == sizeof(SavedMac)) {
                SavedMac d;
                memcpy(&d, output.pbData, sizeof(d));
                if (valid_saved(&d)) saved[savedCount++] = d;
                cn_zero(&d, sizeof(d));
            }
            cn_zero(output.pbData, output.cbData);
            LocalFree(output.pbData);
        }
    }
    RegCloseKey(root);
}

static int save_mac(const SavedMac *d) {
    DATA_BLOB plain = {sizeof(*d), (BYTE*)d}, cipher = {0};
    if (!CryptProtectData(&plain, L"CapillaryNetwork paired Mac", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &cipher)) return 0;
    char id[65];
    cn_hex(d->id, id);
    HKEY root;
    int ok = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, CN_REG_PATH, 0, NULL, 0, KEY_SET_VALUE, NULL, &root, NULL) == ERROR_SUCCESS) {
        ok = RegSetValueExA(root, id, 0, REG_BINARY, cipher.pbData, cipher.cbData) == ERROR_SUCCESS;
        RegCloseKey(root);
    }
    LocalFree(cipher.pbData);
    return ok;
}

static void delete_mac(const uint8_t id[32]) {
    HKEY root;
    char name[65];
    cn_hex(id, name);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, CN_REG_PATH, 0, KEY_SET_VALUE, &root) == ERROR_SUCCESS) {
        RegDeleteValueA(root, name);
        RegCloseKey(root);
    }
}
#endif
