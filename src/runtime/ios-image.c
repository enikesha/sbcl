/* Load the relocation table emitted by tools-for-build/ios-image.lisp.
 * The map and instructions are linked into signed, read-only Mach-O text. */

#include "genesis/sbcl.h"
#include "os.h"
#include "runtime.h"
#include "globals.h"
#include "gc.h"
#include "code.h"
#include "core.h"
#include "interr.h"
#include "ios-image.h"
#include "genesis/symbol.h"
#include "genesis/vector.h"
#include <CommonCrypto/CommonDigest.h>
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMAGE_VERSION 1
/* One core serves both SDKs, so the platform comes from the target compiler,
 * as the image assembly's platform word does. */
#if TARGET_OS_SIMULATOR
#define IMAGE_PLATFORM 2
#else
#define IMAGE_PLATFORM 1
#endif

extern char sbcl_image_text_start[] __attribute__((weak_import));
extern char sbcl_image_text_end[] __attribute__((weak_import));
extern char sbcl_image_slots_start[] __attribute__((weak_import));
extern char sbcl_image_slots_end[] __attribute__((weak_import));
extern char sbcl_image_map_start[] __attribute__((weak_import));
extern char sbcl_image_map_end[] __attribute__((weak_import));
extern char sbcl_image_initial_entry[] __attribute__((weak_import));

struct image_header {
    uword_t version, platform, range_count, slot_count;
    uword_t initial_fun, initial_pc;
    unsigned char core_sha256[CC_SHA256_DIGEST_LENGTH];
};

struct image_range {
    uword_t object, staged_text, linked_offset, length;
};

struct image_slot {
    uword_t kind, value;
};

enum image_slot_kind {
    IMAGE_SLOT_CORE = 1, IMAGE_SLOT_TEXT, IMAGE_SLOT_ALIEN_CELL, IMAGE_SLOT_FOREIGN
};

struct loaded_range {
    uword_t object, canonical, signed_text;
    size_t length;
};

static struct loaded_range *loaded_ranges;
static struct loaded_range *canonical_ranges;
static size_t loaded_count;

static bool contains(uword_t start, size_t len, uword_t addr, size_t size)
{
    return addr >= start && size <= len && addr - start <= len - size;
}

static size_t section_size(const char *start, const char *end)
{
    if (!start || (uword_t)end <= (uword_t)start)
        lose("Missing linked iOS image section");
    return (uword_t)end - (uword_t)start;
}

/* A section can span more than one VM region after dyld has mapped it. */
static void check_protection(uword_t addr, size_t size, vm_prot_t required, vm_prot_t denied,
                             bool check_maximum)
{
    while (size) {
        vm_address_t start = addr;
        vm_size_t length;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t words = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object;
        kern_return_t error = vm_region_64(mach_task_self(), &start, &length,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &words, &object);
        if (error == KERN_SUCCESS && object != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), object);
        if (error != KERN_SUCCESS || !contains(start, length, addr, 1)
            || (info.protection & required) != required
            || (info.protection & denied) || (check_maximum && (info.max_protection & denied)))
            lose("Unexpected protection for iOS image range at %p", (void*)addr);
        size_t available = length - (addr - start);
        if (available >= size) break;
        addr += available;
        size -= available;
    }
}

void ios_image_require_writable(void *address, size_t length)
{
    check_protection((uword_t)address, length, VM_PROT_READ | VM_PROT_WRITE,
                     VM_PROT_EXECUTE, false);
}

void *ios_image_mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset)
{
    if (protection & PROT_EXEC)
        lose("Executable mapping requested by the iOS image runtime");
#ifdef MAP_JIT
    if (flags & MAP_JIT) lose("JIT mapping requested by the iOS image runtime");
#endif
    if (flags & MAP_FIXED)
        check_protection((uword_t)address, length, 0, VM_PROT_EXECUTE, false);
    return mmap(address, length, protection, flags, fd, offset);
}

int ios_image_mprotect(void *address, size_t length, int protection)
{
    if (protection & PROT_EXEC)
        lose("Executable protection requested by the iOS image runtime");
    check_protection((uword_t)address, length, 0, VM_PROT_EXECUTE, false);
    return mprotect(address, length, protection);
}

static const struct image_header *image_header(void)
{
    size_t size = section_size(sbcl_image_map_start, sbcl_image_map_end);
    if (size < sizeof(struct image_header) || (uword_t)sbcl_image_map_start % N_WORD_BYTES)
        lose("Invalid iOS image map header");
    const struct image_header *header = (void*)sbcl_image_map_start;
    if (header->version != IMAGE_VERSION || header->platform != IMAGE_PLATFORM)
        lose("iOS image format or platform mismatch");
    size -= sizeof *header;
    if (!header->range_count || header->range_count > size / sizeof(struct image_range))
        lose("Invalid iOS image range count");
    size -= header->range_count * sizeof(struct image_range);
    size_t slots_size = section_size(sbcl_image_slots_start, sbcl_image_slots_end);
    if (size % sizeof(struct image_slot) || slots_size % N_WORD_BYTES
        || header->slot_count != size / sizeof(struct image_slot)
        || header->slot_count != slots_size / N_WORD_BYTES
        || (uword_t)sbcl_image_slots_start % N_WORD_BYTES)
        lose("Invalid iOS image slot table");
    return header;
}

/* The companion is the --core-length range at offset when the host gave
 * one, such as a core linked into the app executable, and the whole file
 * otherwise. */
void ios_image_validate_file(int fd, os_vm_offset_t offset)
{
    check_protection((uword_t)sbcl_image_map_start,
                     section_size(sbcl_image_map_start, sbcl_image_map_end),
                     VM_PROT_READ, VM_PROT_WRITE, true);
    check_protection((uword_t)sbcl_image_text_start,
                     section_size(sbcl_image_text_start, sbcl_image_text_end),
                     VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_WRITE, true);
    check_protection((uword_t)sbcl_image_slots_start,
                     section_size(sbcl_image_slots_start, sbcl_image_slots_end),
                     VM_PROT_READ | VM_PROT_WRITE, VM_PROT_EXECUTE, true);
    const struct image_header *header = image_header();
    if (header->initial_pc >= section_size(sbcl_image_text_start, sbcl_image_text_end)
        || header->initial_pc % 4
        || sbcl_image_text_start + header->initial_pc != sbcl_image_initial_entry)
        lose("Invalid linked iOS initial entry");

    struct stat info;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode))
        lose("Could not stat iOS image companion");
    off_t start = core_length >= 0 ? offset : 0;
    off_t end = core_length >= 0 ? offset + core_length : info.st_size;
    CC_SHA256_CTX digest;
    unsigned char bytes[16384], actual[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Init(&digest);
    for (off_t pos = start; pos < end;) {
        size_t want = end - pos < (off_t)sizeof bytes ? (size_t)(end - pos) : sizeof bytes;
        ssize_t count = pread(fd, bytes, want, pos);
        if (count <= 0) lose("Could not read iOS image companion");
        CC_SHA256_Update(&digest, bytes, (CC_LONG)count);
        pos += count;
    }
    CC_SHA256_Final(actual, &digest);
    if (memcmp(actual, header->core_sha256, sizeof actual))
        lose("iOS image companion digest mismatch");
}

static uword_t mapped_address(const struct ios_saved_space *spaces, size_t count,
                              uword_t addr, size_t size)
{
    for (size_t i = 0; i < count; ++i) {
        if (contains(spaces[i].original, spaces[i].size, addr, size))
            return spaces[i].mapped + (addr - spaces[i].original);
    }
    lose("iOS image reference outside restored data: %p", (void*)addr);
    return 0;
}

static uword_t translate_pc(uword_t pc, bool to_signed)
{
    const struct loaded_range *ranges = to_signed ? canonical_ranges : loaded_ranges;
    size_t lo = 0, hi = loaded_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const struct loaded_range *range = &ranges[mid];
        uword_t from = to_signed ? range->canonical : range->signed_text;
        if (pc < from) hi = mid;
        else if (pc - from >= range->length) lo = mid + 1;
        else return (to_signed ? range->signed_text : range->canonical) + (pc - from);
    }
    return pc;
}

static int compare_canonical_ranges(const void *left, const void *right)
{
    uword_t a = ((const struct loaded_range*)left)->canonical;
    uword_t b = ((const struct loaded_range*)right)->canonical;
    return (a > b) - (a < b);
}

uword_t ios_image_core_pc(uword_t pc) { return translate_pc(pc, false); }
uword_t ios_image_signed_pc(uword_t pc) { return translate_pc(pc, true); }

static uword_t require_signed_pc(uword_t canonical)
{
    uword_t pc = ios_image_signed_pc(canonical);
    if (pc == canonical || pc % 4)
        lose("iOS image entry does not designate linked text: %p", (void*)canonical);
    return pc;
}

static size_t instruction_bytes(struct code *code)
{
    unsigned int padding = code_trailer_len(code) ? *(unsigned short*)code_fun_table(code) & 31 : 0;
    return code_text_size(code) - padding;
}

static void fix_code_entries(struct code *code)
{
    lispobj *jumps = code_jumptable_start(code);
    unsigned int count = jumptable_count(jumps);
    if (count > (unsigned int)code_text_size(code) / N_WORD_BYTES)
        lose("Invalid iOS image jump table");
    for (unsigned int i = 1; i < count; ++i)
        if (jumps[i]) jumps[i] = require_signed_pc(jumps[i]);

    for_each_simple_fun(i, fun, code, 1, {
        if (fun->self)
            fun->self = require_signed_pc(fun->self);
    });
}

static void fix_saved_entries(uword_t start, size_t length)
{
    lispobj *limit = (void*)(start + length);
    lispobj *where = next_object((void*)start, 0, limit);
    for ( ; where; where = next_object(where, object_size(where), limit)) {
        if (!is_header(*where)) continue;
        switch (widetag_of(where)) {
        case CLOSURE_WIDETAG:
        case FUNCALLABLE_INSTANCE_WIDETAG:
            if (where[1]) where[1] = require_signed_pc(where[1]);
            break;
        case FDEFN_WIDETAG: {
            struct fdefn *fdefn = (void*)where;
            if (fdefn->raw_addr)
                fdefn->raw_addr = (char*)require_signed_pc((uword_t)fdefn->raw_addr);
            break;
        }
        }
    }
}

void ios_image_install(const struct ios_saved_space *spaces, size_t count,
                       lispobj initial_fun, lispobj linkage_names)
{
    const struct image_header *header = image_header();
    const struct image_range *rows = (void*)(header + 1);
    const struct image_slot *slots = (void*)(rows + header->range_count);
    uword_t text = (uword_t)sbcl_image_text_start;
    size_t text_size = section_size(sbcl_image_text_start, sbcl_image_text_end);
    lispobj *destinations = (void*)sbcl_image_slots_start;
    if (loaded_count || mapped_address(spaces, count, header->initial_fun, 1) != initial_fun)
        lose("iOS image initial function mismatch");
    struct vector *names = VECTOR(linkage_names);
    uword_t linkage_count = fixnum_value(names->data[0]);
    for (size_t i = 0; i < count; ++i)
        check_protection(spaces[i].mapped, spaces[i].size,
                         VM_PROT_READ | VM_PROT_WRITE, VM_PROT_EXECUTE, false);

    size_t range_bytes = header->range_count * sizeof *loaded_ranges;
    loaded_ranges = checked_malloc(range_bytes);
    canonical_ranges = checked_malloc(range_bytes);
    uword_t staged_end = 0, signed_end = 0;
    for (size_t i = 0; i < header->range_count; ++i) {
        const struct image_range *row = &rows[i];
        if (!row->length || row->staged_text < row->object
            || (row->object | row->staged_text) % N_WORD_BYTES
            || (row->linked_offset | row->length) % 4
            || !contains(0, text_size, row->linked_offset, row->length))
            lose("Invalid iOS image code range %zu", i);
        uword_t object = mapped_address(spaces, count, row->object, 2 * N_WORD_BYTES);
        uword_t canonical = mapped_address(spaces, count, row->staged_text, row->length);
        if (row->object < staged_end || row->linked_offset < signed_end)
            lose("Overlapping iOS image code ranges");
        struct code *code = (void*)object;
        int nwords = code_total_nwords(code);
        if (widetag_of(&code->header) != CODE_HEADER_WIDETAG || nwords < 2
            || (uword_t)code_text_start(code) != canonical
            || mapped_address(spaces, count, row->object, (size_t)nwords * N_WORD_BYTES) != object
            || instruction_bytes(code) != row->length)
            lose("Mismatched canonical iOS code object in range %zu", i);
        loaded_ranges[i] = (struct loaded_range){object, canonical, text + row->linked_offset, row->length};
        staged_end = row->staged_text + row->length;
        signed_end = row->linked_offset + row->length;
    }
    memcpy(canonical_ranges, loaded_ranges, range_bytes);
    qsort(canonical_ranges, header->range_count, sizeof *canonical_ranges, compare_canonical_ranges);
    for (size_t i = 1; i < header->range_count; ++i) {
        const struct loaded_range *previous = &canonical_ranges[i - 1];
        if (canonical_ranges[i].object < previous->canonical + previous->length)
            lose("Overlapping restored iOS code objects");
    }

    /* Resolve every slot into temporary storage before mutating the image. */
    lispobj *values = checked_malloc(header->slot_count * sizeof *values);
    for (size_t i = 0; i < header->slot_count; ++i) {
        uword_t value = slots[i].value;
        if (destinations[i]) lose("iOS image slot is already initialized");
        switch (slots[i].kind) {
        case IMAGE_SLOT_CORE:
            values[i] = mapped_address(spaces, count, value, 1);
            break;
        case IMAGE_SLOT_TEXT:
        case IMAGE_SLOT_FOREIGN:
            if (value >= text_size || value % 4)
                lose("iOS image slot does not designate signed text");
            values[i] = text + value;
            break;
        case IMAGE_SLOT_ALIEN_CELL:
            if (value >= linkage_count || value >= ALIEN_LINKAGE_SPACE_SIZE / 16)
                lose("iOS image slot has invalid foreign index");
            values[i] = ALIEN_LINKAGE_SPACE_START + 256 * (value / 16) + 8 * (value % 16);
            break;
        default:
            lose("Unknown iOS image slot kind");
        }
    }

    loaded_count = header->range_count;
    lispobj *initial = native_pointer(initial_fun);
    if (widetag_of(initial) != CLOSURE_WIDETAG && widetag_of(initial) != SIMPLE_FUN_WIDETAG)
        lose("Invalid saved iOS initial function");
    if (require_signed_pc(initial[1]) != text + header->initial_pc)
        lose("Saved iOS initial entry does not match linked text");
    struct simple_fun *entry = (void*)(initial[1] - offsetof(struct simple_fun, insts));
    if (widetag_of(&entry->header) != SIMPLE_FUN_WIDETAG
        || component_ptr_from_pc((void*)(text + header->initial_pc))
           != (lispobj*)fun_code_header(entry))
        lose("Cannot resolve the canonical iOS initial entry metadata");

    for (size_t i = 0; i < header->range_count; ++i)
        fix_code_entries((void*)mapped_address(spaces, count, rows[i].object, 2 * N_WORD_BYTES));
    fix_saved_entries(STATIC_SPACE_OBJECTS_START,
                      (uword_t)static_space_free_pointer - STATIC_SPACE_OBJECTS_START);
    fix_saved_entries(DYNAMIC_SPACE_START, dynamic_space_highwatermark() - DYNAMIC_SPACE_START);

    memcpy(destinations, values, header->slot_count * sizeof *values);
    free(values);
}
