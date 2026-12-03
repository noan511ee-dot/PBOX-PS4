// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#include "platform/platform.h"
#include "platform/ime_text.h"
#include "util/log.h"

#include <orbis/ImeDialog.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
int sceSysmoduleLoadModule(uint32_t id);
int sceSysmoduleLoadModuleInternal(uint32_t id);
int sceCommonDialogInitialize(void);
int sceUserServiceGetInitialUser(int32_t* userId);
}

namespace xc::platform {

namespace {

// The public OpenOrbis declaration uses wchar_t*, but this platform's IME
// buffer is UTF-16LE (16-bit code units). wchar_t is 32 bits in our PS4
// compiler target, so use an ABI-identical parameter mirror with char16_t*.
struct ImeDialogSettingUtf16 {
    uint32_t userId;
    OrbisImeType type;
    uint64_t supportedLanguages;
    OrbisButtonLabel enterLabel;
    OrbisInput inputMethod;
    OrbisTextFilter filter;
    uint32_t option;
    uint32_t maxTextLength;
    char16_t* inputTextBuffer;
    float posx;
    float posy;
    OrbisHAlignment horizontalAlignment;
    OrbisVAlignment verticalAlignment;
    const char16_t* placeholder;
    const char16_t* title;
    int8_t reserved[16];
};
static_assert(sizeof(char16_t) == 2, "PS4 IME buffers use UTF-16 code units");
static_assert(sizeof(OrbisImeDialogSetting) == 96, "Unexpected PS4 IME dialog ABI");
static_assert(sizeof(ImeDialogSettingUtf16) == sizeof(OrbisImeDialogSetting), "IME parameter ABI mismatch");
static_assert(offsetof(ImeDialogSettingUtf16, inputTextBuffer) == offsetof(OrbisImeDialogSetting, inputTextBuffer),
              "IME input buffer ABI mismatch");
static_assert(offsetof(ImeDialogSettingUtf16, title) == offsetof(OrbisImeDialogSetting, title),
              "IME title ABI mismatch");

int g_available = -1;
bool g_open = false;
std::u16string g_title;
std::vector<char16_t> g_buffer;
KeyboardKind g_kind = KeyboardKind::Text;

void logTextEvidence(const std::string& text) {
    bool asciiOnly = true;
    bool hasQuestion = false;
    bool hasReplacement = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto ch = static_cast<uint8_t>(text[i]);
        if (ch >= 0x80) asciiOnly = false;
        if (ch == '?') hasQuestion = true;
        if (i + 2 < text.size() && ch == 0xEF && static_cast<uint8_t>(text[i + 1]) == 0xBF &&
            static_cast<uint8_t>(text[i + 2]) == 0xBD)
            hasReplacement = true;
    }
    XC_LOGI("keyboard: accepted text diagnostics (ASCII %s, literal question mark %s, replacement character %s)",
            asciiOnly ? "yes" : "no", hasQuestion ? "yes" : "no", hasReplacement ? "yes" : "no");
}

}  // namespace

bool systemKeyboardAvailable() {
    if (g_available >= 0) return g_available == 1;
    sceSysmoduleLoadModuleInternal(0x80000018); // COMMON_DIALOG
    sceSysmoduleLoadModule(0x0096);             // IME_DIALOG
    int rc = sceCommonDialogInitialize();
    g_available = (rc >= 0 || rc == static_cast<int>(0x80610005)) ? 1 : 0;
    return g_available == 1;
}

bool openSystemKeyboard(const std::string& title, const std::string& text, size_t maxLength, KeyboardKind kind) {
    if (!systemKeyboardAvailable() || g_open) return false;
    int32_t user = -1;
    int userRc = sceUserServiceGetInitialUser(&user);
    if (userRc < 0 || user < 0) {
        XC_LOGW("keyboard: no active PS4 user (0x%08x)", static_cast<unsigned>(userRc));
        return false;
    }

    if (maxLength == 0 || maxLength > 2048) maxLength = 2048;
    ime_text::utf8ToUtf16(title, g_title);
    std::u16string initial;
    ime_text::utf8ToUtf16(text, initial);
    if (initial.size() > maxLength) {
        initial.resize(maxLength);
        if (!initial.empty() && initial.back() >= 0xD800 && initial.back() <= 0xDBFF)
            initial.pop_back();  // never leave a partial surrogate pair
    }

    g_buffer.assign(maxLength + 1, u'\0');
    std::memcpy(g_buffer.data(), initial.data(), initial.size() * sizeof(char16_t));

    ImeDialogSettingUtf16 p{};
    p.userId = static_cast<uint32_t>(user);
    p.supportedLanguages = 0;
    switch (kind) {
        case KeyboardKind::Text: p.type = ORBIS_TYPE_DEFAULT; break;
        case KeyboardKind::Password:
            p.type = ORBIS_TYPE_BASIC_LATIN;
            p.option = 0x4 | 0x2;  // mask password; disable automatic capitalization
            break;
        case KeyboardKind::Number: p.type = ORBIS_TYPE_NUMBER; break;
        case KeyboardKind::Email:
            p.type = ORBIS_TYPE_MAIL;
            p.option = 0x2;  // preserve the exact case typed in the address
            break;
        case KeyboardKind::Url:
            p.type = ORBIS_TYPE_TYPE_URL;
            p.option = 0x2;
            break;
    }
    p.maxTextLength = static_cast<uint32_t>(maxLength);  // UTF-16 units, excluding NUL
    p.inputTextBuffer = g_buffer.data();
    p.posx = 1920 / 2.0f;
    p.posy = 1080 / 2.0f;
    p.horizontalAlignment = ORBIS_H_CENTER;
    p.verticalAlignment = ORBIS_V_CENTER;
    p.title = g_title.c_str();

    const auto* abiParam = reinterpret_cast<const OrbisImeDialogSetting*>(&p);
    int rc = sceImeDialogInit(abiParam, nullptr);
    if (rc != 0) {
        XC_LOGW("sceImeDialogInit failed (kind %d): 0x%08x", static_cast<int>(kind), static_cast<unsigned>(rc));
        return false;
    }
    g_open = true;
    g_kind = kind;
    XC_LOGI("keyboard: opened (kind %d, max length %zu UTF-16 units)", static_cast<int>(kind), maxLength);
    return true;
}

KeyboardStatus pollSystemKeyboard(std::string& text) {
    if (!g_open) return KeyboardStatus::Closed;
    OrbisDialogStatus status = sceImeDialogGetStatus();
    if (status == ORBIS_DIALOG_STATUS_RUNNING) return KeyboardStatus::Open;
    OrbisDialogResult res{};
    int rc = sceImeDialogGetResult(&res);
    sceImeDialogTerm();
    g_open = false;
    XC_LOGI("keyboard: closed (status %d, result 0x%08x, end %d)",
            status, static_cast<unsigned>(rc), res.endstatus);
    if (status != ORBIS_DIALOG_STATUS_STOPPED || rc != 0 || res.endstatus != ORBIS_DIALOG_OK)
        return KeyboardStatus::Cancelled;
    ime_text::utf16ToUtf8(g_buffer.data(), text);
    if (g_kind == KeyboardKind::Password)
        XC_LOGI("keyboard: accepted password input (content diagnostics suppressed)");
    else
        logTextEvidence(text);
    return KeyboardStatus::Accepted;
}

}  // namespace xc::platform
