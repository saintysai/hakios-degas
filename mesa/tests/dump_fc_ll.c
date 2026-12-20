#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/air/nir_air.h"
#include "util/ralloc.h"

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

int main(int argc, char **argv) {
   if (argc < 4) return 1;
   FILE *fp = fopen(argv[1], "rb");
   fseek(fp, 0, SEEK_END); size_t sz = (size_t)ftell(fp); rewind(fp);
   uint8_t *raw = malloc(sz); fread(raw, 1, sz, fp); fclose(fp);
   const uint8_t *data = raw; size_t dsz = sz;
   if (sz >= 8 && be32(raw) == 0xcafebabeu) {
      uint32_t n = be32(raw + 4);
      for (uint32_t i = 0; i < n; i++) {
         const uint8_t *e = raw + 8 + i * 20;
         if (be32(e) == 0x01000017u) { data = raw + be32(e + 8); dsz = be32(e + 12); break; }
      }
   }
   void *ctx = ralloc_context(NULL);
   struct air_metallib lib = {0}; const char *err = NULL;
   if (!air_metallib_parse(ctx, data, dsz, &lib, &err)) { fprintf(stderr, "err: %s\n", err); return 1; }
   for (unsigned i = 0; i < lib.num_functions; i++) {
      if (strcmp(lib.functions[i].name, argv[2]) == 0) {
         const uint8_t *bc = lib.functions[i].bitcode;
         size_t bsz = lib.functions[i].bitcode_size;
         if (bsz >= 20 && le32(bc) == 0x0b17c0deu) {
            uint32_t off = le32(bc + 8), len = le32(bc + 12);
            bc += off; bsz = len;
         }
         FILE *out = fopen(argv[3], "wb");
         fwrite(bc, 1, bsz, out); fclose(out);
         return 0;
      }
   }
   fprintf(stderr, "not found: %s\n", argv[2]);
   return 1;
}
