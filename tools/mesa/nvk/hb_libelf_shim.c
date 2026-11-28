/* Minimal -fPIC static libelf implementation for Mesa NVK's cubin parser.
 * Implements only the 13 read-only in-memory ELF64 symbols used by
 * src/nouveau/cubin/ so libvulkan_nouveau.so avoids non-PIC libelf.a
 * R_X86_64_TPOFF32 TLS relocations and avoids libelf.so.1 / libz.so.1
 * DT_NEEDED dependencies.
 */
#include <libelf.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct Elf_Scn {
   struct Elf *elf;
   size_t idx;
   Elf64_Shdr shdr;
   Elf_Data data;
   int data_init;
};

struct Elf {
   const uint8_t *buf;
   size_t size;
   Elf_Kind kind;
   Elf64_Ehdr ehdr;
   size_t shnum;
   size_t shstrndx;
   struct Elf_Scn *scns;
};

static int g_elf_errno;

unsigned int
elf_version(unsigned int version)
{
   if (version == EV_NONE)
      return EV_CURRENT;
   if (version != EV_CURRENT) {
      g_elf_errno = 1;
      return EV_NONE;
   }
   return EV_CURRENT;
}

int
elf_errno(void)
{
   int e = g_elf_errno;
   g_elf_errno = 0;
   return e;
}

const char *
elf_errmsg(int err)
{
   if (err == 0)
      return NULL;
   return "hb_libelf error";
}

Elf *
elf_memory(char *image, size_t size)
{
   if (!image || size < sizeof(Elf64_Ehdr)) {
      g_elf_errno = 2;
      return NULL;
   }
   struct Elf *e = calloc(1, sizeof(*e));
   if (!e) {
      g_elf_errno = 3;
      return NULL;
   }
   e->buf = (const uint8_t *)image;
   e->size = size;
   if (memcmp(e->buf, ELFMAG, SELFMAG) == 0 && e->buf[EI_CLASS] == ELFCLASS64) {
      e->kind = ELF_K_ELF;
      memcpy(&e->ehdr, e->buf, sizeof(Elf64_Ehdr));
      e->shnum = e->ehdr.e_shnum;
      e->shstrndx = e->ehdr.e_shstrndx;
      if (e->ehdr.e_shoff > 0 && e->shnum > 0 &&
          e->ehdr.e_shoff + e->shnum * sizeof(Elf64_Shdr) <= e->size) {
         e->scns = calloc(e->shnum, sizeof(struct Elf_Scn));
         if (!e->scns) {
            free(e);
            g_elf_errno = 3;
            return NULL;
         }
         const Elf64_Shdr *shdrs = (const Elf64_Shdr *)(e->buf + e->ehdr.e_shoff);
         for (size_t i = 0; i < e->shnum; i++) {
            e->scns[i].elf = e;
            e->scns[i].idx = i;
            e->scns[i].shdr = shdrs[i];
         }
      }
   } else {
      e->kind = ELF_K_NONE;
   }
   return e;
}

int
elf_end(Elf *elf)
{
   if (!elf)
      return 0;
   free(elf->scns);
   free(elf);
   return 0;
}

Elf_Kind
elf_kind(Elf *elf)
{
   return elf ? elf->kind : ELF_K_NONE;
}

Elf64_Ehdr *
elf64_getehdr(Elf *elf)
{
   if (!elf || elf->kind != ELF_K_ELF)
      return NULL;
   return &elf->ehdr;
}

int
elf_getshdrstrndx(Elf *elf, size_t *dst)
{
   if (!elf || !dst || elf->kind != ELF_K_ELF)
      return -1;
   *dst = elf->shstrndx;
   return 0;
}

Elf_Scn *
elf_getscn(Elf *elf, size_t index)
{
   if (!elf || !elf->scns || index >= elf->shnum)
      return NULL;
   return &elf->scns[index];
}

Elf_Scn *
elf_nextscn(Elf *elf, Elf_Scn *scn)
{
   if (!elf || !elf->scns || elf->shnum <= 1)
      return NULL;
   size_t next = scn ? (scn->idx + 1) : 1;
   if (next >= elf->shnum)
      return NULL;
   return &elf->scns[next];
}

Elf64_Shdr *
elf64_getshdr(Elf_Scn *scn)
{
   if (!scn)
      return NULL;
   return &scn->shdr;
}

Elf_Data *
elf_getdata(Elf_Scn *scn, Elf_Data *data)
{
   if (!scn || data != NULL)
      return NULL;
   if (scn->shdr.sh_type == SHT_NOBITS || scn->shdr.sh_size == 0) {
      scn->data.d_buf = NULL;
      scn->data.d_type = ELF_T_BYTE;
      scn->data.d_version = EV_CURRENT;
      scn->data.d_size = scn->shdr.sh_size;
      scn->data.d_off = 0;
      scn->data.d_align = (size_t)scn->shdr.sh_addralign;
      return &scn->data;
   }
   if (scn->shdr.sh_offset + scn->shdr.sh_size > scn->elf->size)
      return NULL;
   scn->data.d_buf = (void *)(scn->elf->buf + scn->shdr.sh_offset);
   scn->data.d_type = ELF_T_BYTE;
   scn->data.d_version = EV_CURRENT;
   scn->data.d_size = scn->shdr.sh_size;
   scn->data.d_off = 0;
   scn->data.d_align = (size_t)scn->shdr.sh_addralign;
   return &scn->data;
}

char *
elf_strptr(Elf *elf, size_t index, size_t offset)
{
   Elf_Scn *scn = elf_getscn(elf, index);
   if (!scn)
      return NULL;
   Elf_Data *d = elf_getdata(scn, NULL);
   if (!d || !d->d_buf || offset >= d->d_size)
      return NULL;
   const char *base = (const char *)d->d_buf;
   const char *p = base + offset;
   const void *nul = memchr(p, '\0', d->d_size - offset);
   return nul ? (char *)p : NULL;
}
