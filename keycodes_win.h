// A Windows virtual-key code as the macOS key code keys.blood and settings.blood know keys by
// (letters, digits, function keys and the keys that show as a cap: ↩ ⇥ ␣ ⌫ ⎋ ⌦ arrows ...).
// Any other key gets 0x1000 + its virtual-key code: its own number, clear of the macOS ones.
// `extended` (LLKHF_EXTENDED) tells the keypad's Enter from Return.
// scripts/test-win-shims.sh checks it against settings.blood's two tables.
#pragma once

static unsigned mac_key_code(unsigned vk, int extended) {
    static const unsigned char letters[26] = {0, 11, 8, 2, 14, 3, 5, 4, 34, 38, 40, 37, 46, 45, 31, 35, 12, 15, 1, 17, 32, 9, 13, 7, 16, 6};
    static const unsigned char digits[10] = {29, 18, 19, 20, 21, 23, 22, 26, 28, 25};
    static const unsigned char fkeys[12] = {122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111};
    if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
    if (vk >= '0' && vk <= '9') return digits[vk - '0'];
    if (vk >= 0x70 && vk <= 0x7B) return fkeys[vk - 0x70];  // VK_F1..VK_F12
    switch (vk) {
    case 0x0D: return extended ? 76 : 36;  // VK_RETURN
    case 0x09: return 48;   // VK_TAB
    case 0x20: return 49;   // VK_SPACE
    case 0x08: return 51;   // VK_BACK
    case 0x1B: return 53;   // VK_ESCAPE
    case 0x14: return 57;   // VK_CAPITAL
    case 0x2E: return 117;  // VK_DELETE
    case 0x25: return 123;  // VK_LEFT
    case 0x27: return 124;  // VK_RIGHT
    case 0x28: return 125;  // VK_DOWN
    case 0x26: return 126;  // VK_UP
    case 0x24: return 115;  // VK_HOME
    case 0x23: return 119;  // VK_END
    case 0x21: return 116;  // VK_PRIOR (Page Up)
    case 0x22: return 121;  // VK_NEXT (Page Down)
    }
    return 0x1000 + vk;
}
