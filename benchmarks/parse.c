#include "ash.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

int main(void)
{
    static const char line[] = "A='one two' tool \"$HOME\" *.c 2>>log | sort && true; false\n";
    Buffer input = {0};
    for (size_t i = 0; i < 128; ++i)
        buf_add(&input, line, sizeof(line) - 1);
    struct timespec start, end;
    const size_t repetitions = 512;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
        return 1;
    for (size_t i = 0; i < repetitions; ++i) {
        Tokens tokens = {0};
        Program program = {0};
        Diagnostic result = lex(input.data, &tokens);
        if (!result.status)
            result = parse(&tokens, &program);
        bool ok = !result.status && program.len == 256;
        program_free(&program);
        tokens_free(&tokens);
        if (!ok) {
            free(input.data);
            return 1;
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end) < 0)
        return 1;
    double seconds =
        (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
    printf("%zu %zu %.9f\n", input.len, repetitions, seconds);
    free(input.data);
    return 0;
}
