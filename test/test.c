/*
 * test - run JavaScript from stdin and print globalThis.result to stdout.
 *
 * Usage: test < script.js
 *   stdout: the string value of globalThis.result (no trailing newline)
 *   exit 0 on success, non-zero on failure.
 *   Comparing the output with an expected value is left to the caller.
 */
#include <duality/duality.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_stream(FILE *f, size_t *len_out)
{
    size_t cap = 256, len = 0;
    char *buf = malloc(cap);

    if (!buf)
        return NULL;
    for (;;) {
        size_t n;
        if (len == cap) {
            char *tmp = realloc(buf, cap * 2);
            if (!tmp) {
                free(buf);
                return NULL;
            }
            buf = tmp;
            cap *= 2;
        }
        n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) {
            if (ferror(f)) {
                free(buf);
                return NULL;
            }
            break;
        }
    }
    *len_out = len;
    return buf;
}

int main(int argc, char **argv)
{
    char *code = NULL;
    size_t code_len = 0, result_len;
    duality_t *h = NULL;
    const char *err, *result;
    int status = 1;

    if (argc != 1) {
        fprintf(stderr, "usage: %s < script.js\n", argv[0]);
        goto done;
    }
    code = read_stream(stdin, &code_len);
    if (!code) {
        fputs("cannot read JavaScript from stdin\n", stderr);
        goto done;
    }

    h = duality_create();
    if (!h) {
        fputs("cannot create duality handle\n", stderr);
        goto done;
    }
    err = duality_eval(h, code, code_len);
    if (err) {
        fprintf(stderr, "JavaScript error: %s\n", err);
        goto done;
    }
    duality_drain_microtasks(h);

    result = duality_get_global_string(h, "result");
    if (!result) {
        fputs("globalThis.result is missing or is not a string\n", stderr);
        status = 2;
        goto done;
    }

    result_len = strlen(result);
    if (fwrite(result, 1, result_len, stdout) != result_len) {
        fputs("cannot write result to stdout\n", stderr);
        goto done;
    }
    if (fflush(stdout) != 0) {
        fputs("cannot flush stdout\n", stderr);
        goto done;
    }
    status = 0;

done:
    duality_destroy(h);
    free(code);
    return status;
}
