/* efi_file.h */
#include "efi_file.h"

#include "efi_out.h"

static const efi_guid kFileInfoGuid = {
    0x09576e92, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};

efi_status mq8b_read_file(efi_file *root, const char16 *name, uint8_t **data, uint64_t *size) {
    efi_file *f;
    efi_status st = root->open(root, &f, name, EFI_FILE_MODE_READ, 0);
    if (st) return st;
    uint64_t info_size = 0;
    efi_file_info *info = 0;
    st = f->get_info(f, &kFileInfoGuid, &info_size, 0);
    if (st == EFI_BUFFER_TOO_SMALL && !(st = g_bs->allocate_pool(EFI_LOADER_DATA, info_size, (void **)&info)))
        st = f->get_info(f, &kFileInfoGuid, &info_size, info);
    if (!st) {
        *size = info->file_size;
        st = g_bs->allocate_pool(EFI_LOADER_DATA, *size ? *size : 1, (void **)data);
    }
    if (info) g_bs->free_pool(info);
    if (!st) {
        uint64_t got = *size;
        st = f->read(f, &got, *data);
        if (!st && got != *size) st = EFI_ABORTED;
        if (st) g_bs->free_pool(*data);
    }
    f->close(f);
    return st;
}

efi_status mq8b_write_file(efi_file *root, const char16 *name, const void *data, uint64_t size) {
    efi_file *f;
    if (root->open(root, &f, name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS)
        f->delete_file(f); /* recreate so no stale tail survives a shorter write */
    efi_status st =
        root->open(root, &f, name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (st) return st;
    uint64_t n = size;
    st = f->write(f, &n, data);
    if (!st && n != size) st = EFI_ABORTED;
    efi_status close_st = f->close(f);
    return st ? st : close_st;
}

int mq8b_file_exists(efi_file *root, const char16 *name) {
    efi_file *f;
    if (root->open(root, &f, name, EFI_FILE_MODE_READ, 0)) return 0;
    f->close(f);
    return 1;
}

int mq8b_delete_file(efi_file *root, const char16 *name) {
    efi_file *f;
    if (root->open(root, &f, name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) return 0;
    f->delete_file(f);
    return !mq8b_file_exists(root, name);
}

void mq8b_ensure_malum_dir(efi_file *root) {
    efi_file *d;
    if (root->open(root, &d, u"\\malum", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0x10 /* EFI_FILE_DIRECTORY */) == EFI_SUCCESS)
        d->close(d);
}

void mq8b_save_log(efi_file *root, const char16 *name) {
    efi_status st = mq8b_write_file(root, name, g_log, g_log_len);
    if (st) out_status("writing the log file", st);
}
