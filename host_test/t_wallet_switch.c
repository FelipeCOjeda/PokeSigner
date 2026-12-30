#include "bs_bip39.h"
#include "bs_signer.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

void bs_platform_random(uint8_t *out, size_t len) {
    FILE *source = fopen("/dev/urandom", "rb");
    assert(source);
    assert(fread(out, 1, len, source) == len);
    fclose(source);
}

int main(void) {
    uint8_t seeds[2][64];
    char descriptors[2][256];
    uint32_t fingerprints[2];
    for (int i = 0; i < 2; i++) {
        uint8_t entropy[32] = {0};
        char mnemonic[400], origin[16];
        entropy[31] = (uint8_t)i;
        assert(bs_bip39_from_entropy(entropy, sizeof(entropy), mnemonic, sizeof(mnemonic)) == 0);
        bs_bip39_seed(mnemonic, "", seeds[i]);
        assert(bs_signer_init(seeds[i]) == BS_OK);
        fingerprints[i] = bs_signer_fingerprint();
        assert(bs_signer_account_watch(0, 0, 0, 2, descriptors[i], sizeof(descriptors[i])) == BS_OK);
        snprintf(origin, sizeof(origin), "%08x", (unsigned)fingerprints[i]);
        assert(strstr(descriptors[i], origin));
    }
    assert(fingerprints[0] != fingerprints[1]);
    assert(strcmp(descriptors[0], descriptors[1]) != 0);
    bs_signer_wipe();
    assert(bs_signer_init(seeds[0]) == BS_OK);
    char first_again[256];
    assert(bs_signer_account_watch(0, 0, 0, 2, first_again, sizeof(first_again)) == BS_OK);
    assert(bs_signer_fingerprint() == fingerprints[0]);
    assert(strcmp(first_again, descriptors[0]) == 0);
    bs_signer_wipe();
    puts("Distinct wallets produce distinct BIP84 descriptors; switching back restores the first.");
}
