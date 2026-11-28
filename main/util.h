#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#define IRIS_VERSION "0.1.0"

void util_init(void);
int64_t now_ms(void);

/* Serialize protocol output so "@{...}" lines never interleave. */
void out_lock(void);
void out_unlock(void);

/* Print s as a JSON string literal (quoted, escaped). */
void json_str(FILE *f, const char *s);
