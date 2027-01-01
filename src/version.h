//
// Created by justanhduc on 24/09/2022.
//

#ifndef LOCALTASKER_VERSION_H
#define LOCALTASKER_VERSION_H

#ifndef LT_VERSION
#define LT_VERSION 2.9.0
#endif

/* Build variant, injected by the Makefile (-DLT_CG_VARIANT / -DLT_BIND_VARIANT).
 * The binaries are not per-variant: `make CGROUP_V2=1` overwrites the same
 * ./local-taskerhub a plain `make` produced, and `make clean` cannot prevent
 * that. Reporting the variant here is what makes a wrong-variant build
 * visible instead of silently failing at server start. */
#ifndef LT_CG_VARIANT
#define LT_CG_VARIANT v1
#endif
#ifndef LT_BIND_VARIANT
#define LT_BIND_VARIANT off
#endif
#ifndef LT_GPU_VARIANT
#ifdef LT_GPU
#define LT_GPU_VARIANT on
#else
#define LT_GPU_VARIANT off
#endif
#endif

/* DEBUG builds are a non-root test channel for automated (AI) testing. They are
 * not a release: no cgroups, no root requirement, and their own binaries /
 * socket / DB so they cannot disturb a production install. */
#ifdef LT_DEBUG_BUILD
#define LT_BUILD_KIND "debug (non-root test build, not for release)"
#else
#define LT_BUILD_KIND "release"
#endif

/* from https://github.com/LLNL/lbann/issues/117
 * and https://gcc.gnu.org/onlinedocs/cpp/Stringizing.html#Stringizing */
#define LT_MAKE_STR(x) _LT_MAKE_STR(x)
#define _LT_MAKE_STR(x) #x

#endif //LOCALTASKER_VERSION_H
