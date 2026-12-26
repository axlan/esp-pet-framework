#pragma once
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, __func__, #c); exit(1); } } while (0)
#define RUN(t) do { t(); printf("ok %s\n", #t); } while (0)
