#ifndef DYNAMIC_ARRAY_H
#define DYNAMIC_ARRAY_H

#include <stddef.h>  // size_t

typedef struct {
  char **data;
  size_t size;     // Number of elements
  size_t capacity; // Allocated slots
} DynamicArray;

// Create a new DynamicArray with given initial capacity
DynamicArray* da_create(size_t init_capacity);

// Add element to end (resizes as needed)
void da_put(DynamicArray *da, const char* val);

// Get element at index (NULL if out of range)
char *da_get(DynamicArray *da, const size_t ind);

// Delete element at index (pack left)
void da_delete(DynamicArray *da, const size_t ind);

// Print each element on a line
void da_print(DynamicArray *da);

// Free entire structure
void da_free(DynamicArray *da);

#endif // DYNAMIC_ARRAY_H
