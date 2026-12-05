#include "ash.h"

#include <stdint.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size > 65536)
        return 0;
    char *input = copy_bytes((const char *)data, size);
    Tokens tokens = {0};
    Program program = {0};
    if (lex(input, &tokens).status == SYNTAX_OK)
        (void)parse(&tokens, &program);
    program_free(&program);
    tokens_free(&tokens);
    free(input);
    return 0;
}

#ifdef ASH_STANDALONE_FUZZ
static uint32_t random_word(void)
{
    static uint32_t state = UINT32_C(0x761cfd27);
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

int main(int argc, char **argv)
{
    static const char alphabet[] = "az09=$~|><;()&!'\" #\t\n\\\140{}";
    long runs;
    if (argc != 2 || !parse_number(argv[1], &runs) || runs <= 0)
        return 2;
    for (long i = 0; i < runs; ++i) {
        uint8_t input[2048];
        size_t n = random_word() % sizeof(input);
        for (size_t j = 0; j < n; ++j) {
            uint32_t r = random_word();
            input[j] = i % 3 ? (uint8_t)alphabet[r % (sizeof(alphabet) - 1)] : (uint8_t)(r & 255);
        }
        LLVMFuzzerTestOneInput(input, n);
    }
    printf("%ld deterministic syntax fuzz inputs, seed 761cfd27\n", runs);
    return 0;
}
#endif
