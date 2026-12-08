#ifndef EAGLEOS_ELF_H
#define EAGLEOS_ELF_H

#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define ELF_MAX_ARGS         64U
#define ELF_MAX_ENVS         64U
#define ELF_USER_STACK_TOP   0x00007FFFFFF00000ULL
#define ELF_USER_STACK_PAGES 64U /* 256 KiB */

/* Default load biases for ET_DYN (PIE executables and PT_INTERP ld.so). */
#define ELF_PIE_LOAD_BASE    0x0000000000400000ULL
#define ELF_LDSO_LOAD_BASE   0x0000000040000000ULL

#define AT_NULL   0ULL
#define AT_PHDR   3ULL
#define AT_PHENT  4ULL
#define AT_PHNUM  5ULL
#define AT_PAGESZ 6ULL
#define AT_BASE   7ULL
#define AT_ENTRY  9ULL
#define AT_SECURE 23ULL
#define AT_RANDOM 25ULL
#define AT_EXECFN 31ULL

struct elf_load_result {
    uint64_t entry_rip;
    uint64_t user_rsp;
    uint64_t brk_start;
};

int elf_load_image(
    const uint8_t *image,
    size_t image_size,
    const char *exec_path,
    const char *const *argv,
    size_t argc,
    const char *const *envp,
    size_t envc,
    struct vmm_address_space *space,
    struct elf_load_result *out
);

int elf_load_from_vfs(
    const char *cwd,
    const char *path,
    const char *const *argv,
    size_t argc,
    const char *const *envp,
    size_t envc,
    struct vmm_address_space *space,
    struct elf_load_result *out
);

#endif
