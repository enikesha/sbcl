#ifndef SBCL_IOS_IMAGE_H
#define SBCL_IOS_IMAGE_H

struct ios_saved_space {
    uword_t original;
    uword_t mapped;
    size_t size;
};

void ios_image_validate_file(int fd, os_vm_offset_t offset);
void ios_image_install(const struct ios_saved_space *spaces, size_t count,
                       lispobj initial_function, lispobj linkage_names);
uword_t ios_image_core_pc(uword_t pc);
uword_t ios_image_signed_pc(uword_t pc);
void ios_image_require_writable(void *address, size_t length);

#endif
