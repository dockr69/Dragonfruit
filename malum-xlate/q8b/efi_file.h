/* Files on the Q8B loader's boot volume. */
#ifndef EFI_FILE_H
#define EFI_FILE_H

#include "efi.h"

/* Reads a whole file into a pool buffer. EFI_NOT_FOUND is returned silently. */
efi_status mq8b_read_file(efi_file *root, const char16 *name, uint8_t **data, uint64_t *size);
efi_status mq8b_write_file(efi_file *root, const char16 *name, const void *data, uint64_t size);
int mq8b_file_exists(efi_file *root, const char16 *name);
/* Deletes the file; nonzero only if it was there and is gone. */
int mq8b_delete_file(efi_file *root, const char16 *name);
void mq8b_ensure_malum_dir(efi_file *root);
void mq8b_save_log(efi_file *root, const char16 *name);

#endif
