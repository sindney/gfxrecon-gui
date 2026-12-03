/* Minimal public-domain SHA-256 for the on-device completion evidence. */
#ifndef GFX_GLES_AGENT_SHA256_H
#define GFX_GLES_AGENT_SHA256_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t state[8]; uint64_t bitcount; uint8_t buffer[64]; size_t index; } gles_sha256_ctx;
void gles_sha256_init(gles_sha256_ctx* ctx);
void gles_sha256_update(gles_sha256_ctx* ctx, const void* data, size_t length);
void gles_sha256_final(gles_sha256_ctx* ctx, uint8_t digest[32]);
void gles_sha256_file(const char* path, uint8_t digest[32]);
#ifdef __cplusplus
}
#endif
#endif
