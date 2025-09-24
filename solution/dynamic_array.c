#include "dynamic_array.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static char *xstrdup(const char *s) {
  if (!s) return NULL;
  char *p = strdup(s);
  if (!p) { perror("strdup"); exit(EXIT_FAILURE); }
  return p;
}

DynamicArray* da_create(size_t init_capacity) {
  if (init_capacity == 0) init_capacity = 4;
  DynamicArray *da = (DynamicArray*)malloc(sizeof(DynamicArray));
  if (!da) { perror("malloc"); exit(EXIT_FAILURE); }
  da->data = (char**)calloc(init_capacity, sizeof(char*));
  if (!da->data) { perror("calloc"); free(da); exit(EXIT_FAILURE); }
  da->size = 0;
  da->capacity = init_capacity;
  return da;
}

static void da_grow(DynamicArray *da) {
  size_t newcap = da->capacity * 2;
  char **nd = (char**)realloc(da->data, newcap * sizeof(char*));
  if (!nd) { perror("realloc"); exit(EXIT_FAILURE); }
  memset(nd + da->capacity, 0, (newcap - da->capacity) * sizeof(char*));
  da->data = nd;
  da->capacity = newcap;
}

void da_put(DynamicArray *da, const char* val) {
  if (!da) return;
  if (da->size == da->capacity) da_grow(da);
  da->data[da->size++] = xstrdup(val ? val : "");
}

char *da_get(DynamicArray *da, const size_t ind) {
  if (!da) return NULL;
  if (ind >= da->size) return NULL;
  return da->data[ind];
}

void da_delete(DynamicArray *da, const size_t ind) {
  if (!da) return;
  if (ind >= da->size) return;
  free(da->data[ind]);
  for (size_t i = ind + 1; i < da->size; i++) {
    da->data[i - 1] = da->data[i];
  }
  da->size--;
  if (da->size < da->capacity) {
    da->data[da->size] = NULL;
  }
}

void da_print(DynamicArray *da) {
  if (!da) return;
  for (size_t i = 0; i < da->size; i++) {
    if (da->data[i]) puts(da->data[i]);
  }
}

void da_free(DynamicArray *da) {
  if (!da) return;
  for (size_t i = 0; i < da->size; i++) free(da->data[i]);
  free(da->data);
  free(da);
}
