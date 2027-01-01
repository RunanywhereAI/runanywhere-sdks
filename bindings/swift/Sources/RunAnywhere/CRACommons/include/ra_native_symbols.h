/**
 * @file ra_native_symbols.h
 * @brief Name lookup for the RACommons functions that Swift binds at runtime.
 */

#ifndef RA_NATIVE_SYMBOLS_H
#define RA_NATIVE_SYMBOLS_H

#ifdef __cplusplus
extern "C" {
#endif

/** Address of the RACommons function called `name`, or NULL when the table does not list it. */
void* ra_native_symbol(const char* name);

#ifdef __cplusplus
}
#endif

#endif /* RA_NATIVE_SYMBOLS_H */
