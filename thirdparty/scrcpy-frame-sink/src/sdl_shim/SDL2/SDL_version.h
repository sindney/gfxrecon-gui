/*
 * Owned stand-in for <SDL2/SDL_version.h>.
 *
 * Upstream compat.h includes this header only to evaluate
 * SDL_VERSION_ATLEAST(). The frame-sink adapter links no SDL runtime, so the
 * macros resolve against a fixed version and no SDL symbol is referenced.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SDL_VERSION_SHIM_H
#define GFXRECON_SDL_VERSION_SHIM_H

#define SDL_MAJOR_VERSION 2
#define SDL_MINOR_VERSION 32
#define SDL_PATCHLEVEL 8

#define SDL_VERSIONNUM(X, Y, Z) ((X) * 1000 + (Y) * 100 + (Z))
#define SDL_COMPILEDVERSION \
    SDL_VERSIONNUM(SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL)
#define SDL_VERSION_ATLEAST(X, Y, Z) \
    (SDL_COMPILEDVERSION >= SDL_VERSIONNUM(X, Y, Z))

#endif
