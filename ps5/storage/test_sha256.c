#include "sha256.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
hex(const unsigned char digest[32], char output[65])
{
    static const char digits[] = "0123456789abcdef";

    for (size_t index = 0; index < 32; ++index) {
        output[index * 2] = digits[digest[index] >> 4];
        output[index * 2 + 1] = digits[digest[index] & 15];
    }
    output[64] = '\0';
}

static void
check(const char *input, const char *expected, size_t stride)
{
    struct lklfb_sha256 context;
    unsigned char digest[32];
    char observed[65];
    size_t length = strlen(input), offset = 0;

    lklfb_sha256_init(&context);
    while (offset < length) {
        size_t amount = stride;
        if (amount > length - offset)
            amount = length - offset;
        lklfb_sha256_update(&context, input + offset, amount);
        offset += amount;
    }
    lklfb_sha256_final(&context, digest);
    hex(digest, observed);
    assert(strcmp(observed, expected) == 0);
}

int
main(void)
{
    check("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 1);
    check("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 1);
    check("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
        7);
    puts("SHA256_TEST_OK vectors=3 incremental_stride=7");
    return (0);
}
