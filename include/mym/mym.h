/*
 * The public C interface of libmym. This header must stay valid C99.
 */
#ifndef MYM_MYM_H
#define MYM_MYM_H

/*
 * MYM_BUILDING_LIBRARY: defined while compiling libmym itself.
 * MYM_STATIC: defined when the C API is compiled straight into a program.
 */
#if defined(MYM_STATIC)
#define MYM_API
#elif defined(_WIN32)
#if defined(MYM_BUILDING_LIBRARY)
#define MYM_API __declspec(dllexport)
#else
#define MYM_API __declspec(dllimport)
#endif
#else
#define MYM_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Values are part of the ABI: append new ones, never renumber. */
typedef enum mym_status {
    MYM_OK = 0,
    MYM_ERROR_INVALID_ARGUMENT = 1,
    MYM_ERROR_OUT_OF_MEMORY = 2,
    MYM_ERROR_INTERNAL = 3,

    /* Not a status. Keeps the enum 32 bits wide as values are added. */
    MYM_STATUS_MAX_ENUM = 0x7fffffff
} mym_status;

/* An emulated machine. Opaque; owned by the caller. */
typedef struct mym_machine mym_machine;

/* The library version, e.g. "0.1.0". Static storage; do not free. */
MYM_API const char* mym_version(void);

/* A description of a status, never NULL. Static storage; do not free. */
MYM_API const char* mym_status_string(mym_status status);

/*
 * Creates a machine and stores it in *out. On failure *out is set to NULL.
 * Release it with mym_machine_destroy.
 */
MYM_API mym_status mym_machine_create(mym_machine** out);

/* Destroys a machine. NULL is allowed and does nothing. */
MYM_API void mym_machine_destroy(mym_machine* machine);

#ifdef __cplusplus
}
#endif

#endif /* MYM_MYM_H */
