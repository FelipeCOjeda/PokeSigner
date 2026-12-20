#include "bs_bip39.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    uint32_t random = 0x12345678;
    for (int words = 12; words <= 24; words += 3) {
        uint16_t prefix[23] = {0};
        for (int sample = 0; sample < 3; sample++) {
            char mnemonic[300] = {0};
            size_t pos = 0;
            for (int i = 0; i < words - 1; i++) {
                random = random * 1664525u + 1013904223u;
                prefix[i] = sample == 0 ? 0 : (uint16_t)(random >> 21);
                pos += snprintf(mnemonic + pos, sizeof(mnemonic) - pos, "%s ", BS_BIP39_WORDS[prefix[i]]);
            }
            uint8_t allowed[256], entropy[32];
            const int expected = 1 << (11 - words / 3);
            assert(bs_bip39_last_words(prefix, words - 1, allowed) == expected);
            int found = 0;
            for (int i = 0; i < 2048; i++) {
                strcpy(mnemonic + pos, BS_BIP39_WORDS[i]);
                size_t len = 0;
                const int valid = bs_bip39_to_entropy(mnemonic, entropy, &len) == 0;
                assert(valid == !!(allowed[i / 8] & (1u << (i % 8))));
                found += valid;
            }
            assert(found == expected);
        }
        printf("%d words: %d valid final words verified\n", words, 1 << (11 - words / 3));
    }
    return 0;
}
