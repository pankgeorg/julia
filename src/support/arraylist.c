// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>
#ifdef __wasi__
#include <errno.h>
#endif

#include "dtypes.h"
#include "arraylist.h"

#ifdef __cplusplus
extern "C" {
#endif

arraylist_t *arraylist_new(arraylist_t *a, size_t size)
{
    a->len = 0;
    if (size <= AL_N_INLINE) {
        a->items = &a->_space[0];
        a->max = AL_N_INLINE;
    }
    else {
        a->items = (void**)malloc_s(size*sizeof(void*));
        a->max = size;
    }
    return a;
}

void arraylist_free(arraylist_t *a)
{
    if (a->items != &a->_space[0])
        LLT_FREE(a->items);
    a->len = 0;
    a->max = AL_N_INLINE;
    a->items = &a->_space[0];
}

void arraylist_grow(arraylist_t *a, size_t n)
{
    size_t len = a->len;
    size_t newlen = len + n;
    if (newlen > a->max) {
        if (a->items == &a->_space[0]) {
            void **p = (void**)malloc_s((a->len+n)*sizeof(void*));
            memcpy(p, a->items, len * sizeof(void*));
            a->items = p;
            a->max = newlen;
        }
        else {
            size_t nm = a->max * 2;
            if (nm == 0)
                nm = 1;
            while (newlen > nm)
                nm *= 2;
            void **p = (void**)realloc_s(a->items, nm * sizeof(void*));
            a->items = p;
            a->max = nm;
        }
    }
    a->len = newlen;
}

void arraylist_push(arraylist_t *a, void *elt)
{
    arraylist_grow(a, 1);
    a->items[a->len - 1] = elt;
}

void *arraylist_pop(arraylist_t *a)
{
    if (a->len == 0) return NULL;
    void *p = a->items[--a->len];
    a->items[a->len] = NULL;
    return p;
}

// small arraylist

small_arraylist_t *small_arraylist_new(small_arraylist_t *a, uint32_t size)
{
    a->len = 0;
    if (size <= SMALL_AL_N_INLINE) {
        a->items = &a->_space[0];
        a->max = SMALL_AL_N_INLINE;
    }
    else {
        a->items = (void**)malloc_s(size*sizeof(void*));
        a->max = size;
    }
    return a;
}

void small_arraylist_free(small_arraylist_t *a)
{
    if (a->items != &a->_space[0])
        LLT_FREE(a->items);
    a->len = 0;
    a->max = SMALL_AL_N_INLINE;
    a->items = &a->_space[0];
}

JL_DLLEXPORT void small_arraylist_grow(small_arraylist_t *a, uint32_t n)
{
    size_t len = a->len;
    size_t newlen = len + n;
    if (newlen > a->max) {
        if (a->items == &a->_space[0]) {
            void **p = (void**)malloc_s((a->len+n)*sizeof(void*));
            memcpy(p, a->items, len * sizeof(void*));
            a->items = p;
            a->max = newlen;
        }
        else {
            size_t nm = a->max * 2;
            if (nm == 0)
                nm = 1;
            while (newlen > nm)
                nm *= 2;
            void **p = (void**)realloc_s(a->items, nm * sizeof(void*));
            a->items = p;
            a->max = nm;
        }
    }
    a->len = newlen;
}

void small_arraylist_push(small_arraylist_t *a, void *elt)
{
    small_arraylist_grow(a, 1);
    a->items[a->len - 1] = elt;
}

void *small_arraylist_pop(small_arraylist_t *a)
{
    if (a->len == 0) return NULL;
    void *p = a->items[--a->len];
    a->items[a->len] = NULL;
    return p;
}

#ifdef _OS_WASI_
static int try_reserve(void ***items, void **space, size_t len, size_t *max, size_t capacity)
{
    if (capacity <= *max)
        return 1;
    const size_t limit = SIZE_MAX / sizeof(void*);
    if (capacity > limit)
        return 0;
    size_t doubled = *max <= limit / 2 ? *max * 2 : limit;
    size_t n = capacity > doubled ? capacity : doubled;
    int inline_items = *items == space;
    int saved_errno = errno;
    void **new_items = inline_items ? (void**)malloc(n * sizeof(void*)) : (void**)realloc(*items, n * sizeof(void*));
    errno = saved_errno;
    if (new_items == NULL)
        return 0;
    if (inline_items)
        memcpy(new_items, space, len * sizeof(void*));
    *items = new_items;
    *max = n;
    return 1;
}

int arraylist_try_reserve(arraylist_t *list, size_t capacity)
{
    return try_reserve(&list->items, list->_space, list->len, &list->max, capacity);
}

int small_arraylist_try_reserve(small_arraylist_t *list, size_t capacity)
{
    return try_reserve(&list->items, list->_space, list->len, &list->max, capacity);
}
#endif

#ifdef __cplusplus
}
#endif
