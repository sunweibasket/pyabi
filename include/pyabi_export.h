/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: pyabi_export.h
 * Description: Cross-platform symbol export/import macro for the pyabi shared library.
 *
 ** ############################################################################################# */
#ifndef PYABI_EXPORT_H
#define PYABI_EXPORT_H

#if defined(_WIN32) || defined(_WIN64)
    #ifdef PYABI_EXPORTS
        #define PYABI_API __declspec(dllexport)
    #else
        #define PYABI_API __declspec(dllimport)
    #endif
    #define PYABI_CALL __cdecl
#else
    #ifdef PYABI_EXPORTS
        #define PYABI_API __attribute__((visibility("default")))
    #else
        #define PYABI_API
    #endif
    #define PYABI_CALL
#endif

#ifdef __cplusplus
    #define PYABI_EXTERN_C extern "C"
#else
    #define PYABI_EXTERN_C
#endif

#endif /* PYABI_EXPORT_H */
