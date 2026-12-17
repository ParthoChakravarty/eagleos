#include <eagleos/elf.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/pmm.h>
#include <eagleos/string.h>
#include <eagleos/vfs.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ELF_MAGIC_0     0x7FU
#define ELF_MAGIC_1     'E'
#define ELF_MAGIC_2     'L'
#define ELF_MAGIC_3     'F'
#define ELFCLASS64      2U
#define ELFDATA2LSB     1U
#define EV_CURRENT      1U
#define ET_EXEC         2U
#define ET_DYN          3U
#define EM_X86_64       62U
#define PT_LOAD         1U
#define PT_INTERP       3U
#define PT_PHDR         6U

#define PF_X            0x1U
#define PF_W            0x2U

#define ELF_USER_MIN_VA 0x0000000000001000ULL
#define ELF_USER_MAX_VA 0x00007FFFF0000000ULL
#define ELF_MAX_FILE    (16U * 1024U * 1024U)
#define ELF_MAX_PHNUM   64U

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed));

struct elf_loaded_info {
    uint64_t entry_rip;
    uint64_t phdr_vaddr;
    uint64_t phentsize;
    uint64_t phnum;
    uint64_t highest_va_end;
    uint64_t load_bias;
    bool has_interp;
    char interp_path[VFS_PATH_MAX];
};

static bool write_to_space(
    struct vmm_address_space *space,
    uint64_t user_va,
    const void *src,
    size_t len
)
{
    const uint8_t *in = (const uint8_t *)src;
    size_t done = 0;

    while (done < len) {
        uint64_t va = user_va + (uint64_t)done;
        uint64_t phys = 0;
        if (!vmm_translate(space, va, &phys)) { return false; }

        size_t page_off = (size_t)(va & (VMM_PAGE_SIZE - 1ULL));
        size_t chunk = (size_t)VMM_PAGE_SIZE - page_off;
        if (chunk > len - done) { chunk = len - done; }

        void *dst = pmm_phys_to_virt(phys);
        if (dst == NULL) { return false; }

        memcpy(dst, in + done, chunk);
        done += chunk;
    }
    return true;
}

static int load_elf_segments(
    const uint8_t *image,
    size_t image_size,
    uint64_t dyn_load_bias,
    struct vmm_address_space *space,
    struct elf_loaded_info *info
)
{
    if (image == NULL || space == NULL || info == NULL ||
        image_size < sizeof(struct elf64_ehdr)) {
        return -ENOEXEC;
    }

    const struct elf64_ehdr *ehdr = (const struct elf64_ehdr *)image;
    if (ehdr->e_ident[0] != ELF_MAGIC_0 || ehdr->e_ident[1] != ELF_MAGIC_1 ||
        ehdr->e_ident[2] != ELF_MAGIC_2 || ehdr->e_ident[3] != ELF_MAGIC_3 ||
        ehdr->e_ident[4] != ELFCLASS64 || ehdr->e_ident[5] != ELFDATA2LSB ||
        ehdr->e_ident[6] != EV_CURRENT ||
        (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) ||
        ehdr->e_machine != EM_X86_64 ||
        ehdr->e_phentsize < sizeof(struct elf64_phdr) ||
        ehdr->e_phnum == 0 || ehdr->e_phnum > ELF_MAX_PHNUM) {
        return -ENOEXEC;
    }

    uint64_t ph_total = (uint64_t)ehdr->e_phnum * (uint64_t)ehdr->e_phentsize;
    if (ehdr->e_phoff > image_size || ph_total > image_size - ehdr->e_phoff) {
        return -ENOEXEC;
    }

    uint64_t load_bias = (ehdr->e_type == ET_DYN) ? dyn_load_bias : 0ULL;
    if ((load_bias & (VMM_PAGE_SIZE - 1ULL)) != 0ULL) {
        return -EINVAL;
    }
    if (ehdr->e_entry > ELF_USER_MAX_VA - load_bias) {
        return -ENOEXEC;
    }
    uint64_t entry_rip = load_bias + ehdr->e_entry;
    if (entry_rip < ELF_USER_MIN_VA || entry_rip >= ELF_USER_MAX_VA) {
        return -ENOEXEC;
    }

    memset(info, 0, sizeof(*info));
    size_t loaded_segments = 0;
    uint64_t highest_va_end = (load_bias != 0ULL) ? load_bias : 0x0000000000400000ULL;
    uint64_t phdr_vaddr = 0ULL;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)(
            image + ehdr->e_phoff + (uint64_t)i * (uint64_t)ehdr->e_phentsize
        );

        if (ph->p_type == PT_PHDR) {
            if (ph->p_vaddr <= ELF_USER_MAX_VA - load_bias) {
                phdr_vaddr = load_bias + ph->p_vaddr;
            }
            continue;
        }

        if (ph->p_type == PT_INTERP) {
            if (ph->p_filesz == 0 || ph->p_filesz >= sizeof(info->interp_path) ||
                ph->p_offset > image_size || ph->p_filesz > image_size - ph->p_offset) {
                return -ENOEXEC;
            }
            memcpy(info->interp_path, image + ph->p_offset, (size_t)ph->p_filesz);
            info->interp_path[ph->p_filesz] = '\0';
            if (info->interp_path[0] != '/') {
                return -ENOEXEC;
            }
            info->has_interp = true;
            continue;
        }

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) { continue; }

        if (ph->p_filesz > ph->p_memsz || ph->p_offset > image_size ||
            ph->p_filesz > image_size - ph->p_offset ||
            ph->p_vaddr > ELF_USER_MAX_VA - load_bias) {
            return -ENOEXEC;
        }

        uint64_t seg_start = load_bias + ph->p_vaddr;
        if (seg_start < ELF_USER_MIN_VA || seg_start >= ELF_USER_MAX_VA ||
            ph->p_memsz > ELF_USER_MAX_VA - seg_start) {
            return -ENOEXEC;
        }

        if (phdr_vaddr == 0ULL &&
            ehdr->e_phoff >= ph->p_offset &&
            ehdr->e_phoff < ph->p_offset + ph->p_filesz) {
            phdr_vaddr = seg_start + (ehdr->e_phoff - ph->p_offset);
        }

        uint64_t seg_file_end = seg_start + ph->p_filesz;
        uint64_t seg_mem_end = seg_start + ph->p_memsz;
        uint64_t page_start = seg_start & ~(VMM_PAGE_SIZE - 1ULL);
        uint64_t page_end = (seg_mem_end + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);

        uint64_t page_flags = VMM_FLAG_USER;
        if ((ph->p_flags & PF_W) != 0U) { page_flags |= VMM_FLAG_WRITABLE; }
        if ((ph->p_flags & PF_X) == 0U) { page_flags |= VMM_FLAG_NO_EXECUTE; }

        for (uint64_t va = page_start; va < page_end; va += VMM_PAGE_SIZE) {
            uint64_t phys = 0;
            void *page_virt = NULL;

            if (vmm_translate(space, va, &phys)) {
                phys &= ~(VMM_PAGE_SIZE - 1ULL);
                page_virt = pmm_phys_to_virt(phys);
                if (page_virt == NULL) { return -EFAULT; }
                uint64_t merged_flags = page_flags;
                if (vmm_check_user_range(space, va, VMM_PAGE_SIZE, true)) {
                    merged_flags |= VMM_FLAG_WRITABLE;
                }
                /* If an earlier PT_LOAD segment on this shared page was executable, keep PF_X. */
                for (uint16_t j = 0; j < i; j++) {
                    const struct elf64_phdr *prev_ph = (const struct elf64_phdr *)(
                        image + ehdr->e_phoff + (uint64_t)j * (uint64_t)ehdr->e_phentsize
                    );
                    if (prev_ph->p_type == PT_LOAD && prev_ph->p_memsz > 0 &&
                        (prev_ph->p_flags & PF_X) != 0U) {
                        uint64_t p_lo = (load_bias + prev_ph->p_vaddr) & ~(VMM_PAGE_SIZE - 1ULL);
                        uint64_t p_hi = (load_bias + prev_ph->p_vaddr + prev_ph->p_memsz + VMM_PAGE_SIZE - 1ULL)
                                        & ~(VMM_PAGE_SIZE - 1ULL);
                        if (va >= p_lo && va < p_hi) {
                            merged_flags &= ~VMM_FLAG_NO_EXECUTE;
                            break;
                        }
                    }
                }
                if (!vmm_map_page_in(space, va, phys, merged_flags)) { return -ENOMEM; }
            } else {
                page_virt = pmm_alloc_page();
                if (page_virt == NULL) { return -ENOMEM; }
                phys = pmm_virt_to_phys(page_virt);
                if (!vmm_map_page_in(space, va, phys, page_flags)) {
                    (void)pmm_free_page(page_virt);
                    return -ENOMEM;
                }
            }

            uint64_t copy_lo = (va > seg_start) ? va : seg_start;
            uint64_t copy_hi = (va + VMM_PAGE_SIZE < seg_file_end)
                                   ? (va + VMM_PAGE_SIZE) : seg_file_end;
            if (copy_lo < copy_hi) {
                memcpy((uint8_t *)page_virt + (copy_lo - va),
                       image + ph->p_offset + (copy_lo - seg_start),
                       (size_t)(copy_hi - copy_lo));
            }
        }

        uint32_t vma_prot = VMA_PROT_READ;
        if ((ph->p_flags & PF_W) != 0U) { vma_prot |= VMA_PROT_WRITE; }
        if ((ph->p_flags & PF_X) != 0U) { vma_prot |= VMA_PROT_EXEC; }
        (void)vmm_vma_add_locked(space, page_start, page_end, vma_prot, VMA_FLAG_ELF,
                                 NULL, ph->p_offset & ~(VMM_PAGE_SIZE - 1ULL), ph->p_filesz);

        if (page_end > highest_va_end) { highest_va_end = page_end; }
        loaded_segments++;
    }

    if (loaded_segments == 0) { return -ENOEXEC; }

    info->entry_rip = entry_rip;
    info->phdr_vaddr = phdr_vaddr;
    info->phentsize = (uint64_t)ehdr->e_phentsize;
    info->phnum = (uint64_t)ehdr->e_phnum;
    info->highest_va_end = highest_va_end;
    info->load_bias = load_bias;
    return 0;
}

static int build_initial_user_stack(
    struct vmm_address_space *space,
    const char *exec_path,
    const char *const *argv,
    size_t argc,
    const char *const *envp,
    size_t envc,
    const struct elf_loaded_info *exec_info,
    uint64_t at_base,
    uint64_t *user_rsp_out
)
{
    const uint64_t stack_bytes = (uint64_t)ELF_USER_STACK_PAGES * VMM_PAGE_SIZE;
    const uint64_t stack_bottom = ELF_USER_STACK_TOP - stack_bytes;

    for (size_t i = 0; i < ELF_USER_STACK_PAGES; i++) {
        void *page = pmm_alloc_page();
        if (page == NULL) { return -ENOMEM; }
        uint64_t phys = pmm_virt_to_phys(page);
        uint64_t va = stack_bottom + (uint64_t)i * VMM_PAGE_SIZE;
        if (!vmm_map_page_in(space, va, phys,
                             VMM_FLAG_WRITABLE | VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE)) {
            (void)pmm_free_page(page);
            return -ENOMEM;
        }
    }
    (void)vmm_vma_add_locked(space, stack_bottom, ELF_USER_STACK_TOP,
                             VMA_PROT_READ | VMA_PROT_WRITE, VMA_FLAG_STACK,
                             NULL, 0ULL, 0ULL);

    if (argv == NULL) { argc = 0U; }
    if (envp == NULL) { envc = 0U; }
    if (argc > ELF_MAX_ARGS) { argc = ELF_MAX_ARGS; }
    if (envc > ELF_MAX_ENVS) { envc = ELF_MAX_ENVS; }
    uint64_t sp = ELF_USER_STACK_TOP;

    const char *fn = (exec_path != NULL && exec_path[0] != '\0') ? exec_path : "/";
    size_t fn_len = strlen(fn) + 1U;
    if (fn_len > 512U || sp - fn_len < stack_bottom + 1024U) { return -E2BIG; }
    sp -= fn_len;
    uint64_t execfn_user_ptr = sp;
    if (!write_to_space(space, sp, fn, fn_len)) { return -EFAULT; }

    uint64_t env_ptrs[ELF_MAX_ENVS];
    for (size_t i = envc; i > 0; i--) {
        const char *es = (envp[i - 1U] != NULL) ? envp[i - 1U] : "";
        size_t len = strlen(es) + 1U;
        if (len > 512U || sp - len < stack_bottom + 1024U) { return -E2BIG; }
        sp -= len;
        env_ptrs[i - 1U] = sp;
        if (!write_to_space(space, sp, es, len)) { return -EFAULT; }
    }

    uint64_t arg_ptrs[ELF_MAX_ARGS];
    for (size_t i = argc; i > 0; i--) {
        const char *as = (argv[i - 1U] != NULL) ? argv[i - 1U] : "";
        size_t len = strlen(as) + 1U;
        if (len > 512U || sp - len < stack_bottom + 1024U) { return -E2BIG; }
        sp -= len;
        arg_ptrs[i - 1U] = sp;
        if (!write_to_space(space, sp, as, len)) { return -EFAULT; }
    }

    /* Place 16 bytes for AT_RANDOM (used by mlibc startup & stack canary). */
    sp &= ~15ULL;
    if (sp - 16ULL < stack_bottom + 1024U) { return -E2BIG; }
    sp -= 16ULL;
    uint64_t random_user_ptr = sp;
    const uint64_t random_seed[2] = {
        0x51A7E05864C0FFEEULL ^ exec_info->entry_rip ^ exec_info->phdr_vaddr,
        0x9E3779B97F4A7C15ULL ^ execfn_user_ptr ^ at_base
    };
    if (!write_to_space(space, sp, random_seed, sizeof(random_seed))) { return -EFAULT; }

    const uint64_t auxv[20] = {
        AT_PHDR,   exec_info->phdr_vaddr,
        AT_PHENT,  exec_info->phentsize,
        AT_PHNUM,  exec_info->phnum,
        AT_PAGESZ, VMM_PAGE_SIZE,
        AT_BASE,   at_base,
        AT_ENTRY,  exec_info->entry_rip,
        AT_SECURE, 0ULL,
        AT_RANDOM, random_user_ptr,
        AT_EXECFN, execfn_user_ptr,
        AT_NULL,   0ULL
    };
    const size_t total_qwords = 1U + argc + 1U + envc + 1U + 20U;
    if ((total_qwords & 1U) != 0U) { sp -= 8ULL; }

    uint64_t frame_bytes = (uint64_t)total_qwords * sizeof(uint64_t);
    if (sp < stack_bottom + frame_bytes) { return -E2BIG; }

    uint64_t cursor = sp - frame_bytes;
    uint64_t final_rsp = cursor;
    uint64_t argc64 = (uint64_t)argc;
    uint64_t zero = 0ULL;

    if (!write_to_space(space, cursor, &argc64, 8U)) { return -EFAULT; }
    cursor += 8ULL;

    for (size_t i = 0; i < argc; i++) {
        if (!write_to_space(space, cursor, &arg_ptrs[i], 8U)) { return -EFAULT; }
        cursor += 8ULL;
    }
    if (!write_to_space(space, cursor, &zero, 8U)) { return -EFAULT; }
    cursor += 8ULL;

    for (size_t i = 0; i < envc; i++) {
        if (!write_to_space(space, cursor, &env_ptrs[i], 8U)) { return -EFAULT; }
        cursor += 8ULL;
    }
    if (!write_to_space(space, cursor, &zero, 8U)) { return -EFAULT; }
    cursor += 8ULL;

    if (!write_to_space(space, cursor, auxv, sizeof(auxv))) { return -EFAULT; }

    *user_rsp_out = final_rsp;
    return 0;
}

static int read_vfs_file_alloc(const char *cwd, const char *path, uint8_t **buf_out, size_t *size_out)
{
    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    struct vfs_stat st;
    rc = vfs_stat("/", normalized, &st);
    if (rc < 0) { return rc; }
    if (st.st_type != VFS_TYPE_FILE) { return -EACCES; }
    if (st.st_size < sizeof(struct elf64_ehdr) || st.st_size > ELF_MAX_FILE) {
        return -ENOEXEC;
    }

    uint8_t *image = (uint8_t *)kmalloc((size_t)st.st_size);
    if (image == NULL) { return -ENOMEM; }

    struct vfs_fd_table *fds = vfs_kernel_fd_table();
    int fd = vfs_open(fds, "/", normalized, VFS_O_RDONLY, 0);
    if (fd < 0) { kfree(image); return fd; }

    size_t total_read = 0;
    while (total_read < (size_t)st.st_size) {
        int64_t n = vfs_read(fds, fd, image + total_read, (size_t)st.st_size - total_read);
        if (n <= 0) { break; }
        total_read += (size_t)n;
    }
    (void)vfs_close(fds, fd);

    if (total_read != (size_t)st.st_size) {
        kfree(image);
        return -EIO;
    }

    *buf_out = image;
    *size_out = total_read;
    return 0;
}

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
)
{
    if (image == NULL || space == NULL || out == NULL) { return -ENOEXEC; }

    struct elf_loaded_info exec_info;
    int rc = load_elf_segments(image, image_size, ELF_PIE_LOAD_BASE, space, &exec_info);
    if (rc < 0) { return rc; }
    if (exec_info.has_interp) { return -ENOTSUP; }

    uint64_t user_rsp = 0;
    rc = build_initial_user_stack(space, exec_path, argv, argc, envp, envc, &exec_info, 0ULL, &user_rsp);
    if (rc < 0) { return rc; }

    out->entry_rip = exec_info.entry_rip;
    out->user_rsp = user_rsp;
    out->brk_start = exec_info.highest_va_end;
    return 0;
}

int elf_load_from_vfs(
    const char *cwd,
    const char *path,
    const char *const *argv,
    size_t argc,
    const char *const *envp,
    size_t envc,
    struct vmm_address_space *space,
    struct elf_load_result *out
)
{
    if (!vfs_is_initialized() || path == NULL || space == NULL || out == NULL) {
        return -EINVAL;
    }

    char normalized[VFS_PATH_MAX];
    int rc = vfs_normalize_path(cwd, path, normalized, sizeof(normalized));
    if (rc < 0) { return rc; }

    uint8_t *image = NULL;
    size_t image_size = 0;
    rc = read_vfs_file_alloc("/", normalized, &image, &image_size);
    if (rc < 0) { return rc; }

    struct elf_loaded_info exec_info;
    rc = load_elf_segments(image, image_size, ELF_PIE_LOAD_BASE, space, &exec_info);
    kfree(image);
    if (rc < 0) { return rc; }

    uint64_t entry_rip = exec_info.entry_rip;
    uint64_t at_base = 0ULL;

    if (exec_info.has_interp) {
        uint8_t *interp_img = NULL;
        size_t interp_size = 0;
        rc = read_vfs_file_alloc("/", exec_info.interp_path, &interp_img, &interp_size);
        if (rc < 0) { return rc; }

        struct elf_loaded_info interp_info;
        rc = load_elf_segments(interp_img, interp_size, ELF_LDSO_LOAD_BASE, space, &interp_info);
        kfree(interp_img);
        if (rc < 0) { return rc; }
        if (interp_info.has_interp) { return -ELOOP; }

        entry_rip = interp_info.entry_rip;
        at_base = interp_info.load_bias;
    }

    uint64_t user_rsp = 0;
    rc = build_initial_user_stack(space, normalized, argv, argc, envp, envc,
                                  &exec_info, at_base, &user_rsp);
    if (rc < 0) { return rc; }

    out->entry_rip = entry_rip;
    out->user_rsp = user_rsp;
    out->brk_start = exec_info.highest_va_end;
    return 0;
}
