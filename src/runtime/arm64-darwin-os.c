#include "thread.h"
#include "gc.h"
#include "code.h"
#ifdef SBCL_IOS_IMAGE
#include "ios-image.h"
#endif
#ifdef LISP_FEATURE_IOS
#include <libkern/OSCacheControl.h>
#endif

void jit_patch(lispobj* address, lispobj value) {
#ifdef SBCL_IOS_IMAGE
    ios_image_require_writable(address, sizeof *address);
#endif
    THREAD_JIT_WP(0);
    *address = value;
    THREAD_JIT_WP(1);
}

void jit_copy_code_insts(lispobj dst, lispobj* src)
{
#ifdef SBCL_IOS_IMAGE
    lose("Runtime code generation requested by the iOS image runtime");
#endif
    lispobj* aligned_src = (lispobj*)(src + ((uword_t)src & N_WORD_BYTES)); // align up
    struct code* code = (struct code*)(dst-OTHER_POINTER_LOWTAG);
    int nwords = code_total_nwords(code);
    gc_assert(code_total_nwords((struct code*)aligned_src));
    THREAD_JIT_WP(0);
    // Leave the header word alone
    memcpy(&code->boxed_size, aligned_src + 1, (nwords-1)<<WORD_SHIFT);
    for_each_simple_fun(i, fun, code, 1, { fun->self = fun_self_from_baseptr(fun); })
    THREAD_JIT_WP(1);
    free(src);
    // FINISH-FIXUPS didn't call SB-VM:SANCTIFY-FOR-EXECUTION
    // because the copy of the code on which it operates was only temporary.
    os_flush_icache((os_vm_address_t)code, nwords * sizeof(lispobj));
}

void jit_copy_code_constants(lispobj lispcode, lispobj constants)
{
    struct code* code = (void*)(lispcode - OTHER_POINTER_LOWTAG);
    gc_assert(header_widetag(code->header) == CODE_HEADER_WIDETAG);
    struct vector* v = VECTOR(constants);
    gc_assert(header_widetag(v->header) == SIMPLE_VECTOR_WIDETAG);
    gc_assert(find_page_index((void*)code) >= 0);
#ifdef SBCL_IOS_IMAGE
    ios_image_require_writable(&code->constants, vector_len(v) * N_WORD_BYTES);
#endif

    sigset_t mask;
    block_blockable_signals(&mask);
    THREAD_JIT_WP(0);
    gc_card_mark[addr_to_card_index(code)] = CARD_MARKED;
    SET_WRITTEN_FLAG((lispobj*)code);
    memcpy(&code->constants, v->data, vector_len(v) * N_WORD_BYTES);
    THREAD_JIT_WP(1);
    thread_sigmask(SIG_SETMASK, &mask, 0);
}

void jit_memcpy(void* dst, void* src, size_t n) {
#ifdef SBCL_IOS_IMAGE
    ios_image_require_writable(dst, n);
#endif
    THREAD_JIT_WP(0);
    memcpy(dst, src, n);
    THREAD_JIT_WP(1);
}

void jit_patch_code(lispobj code, lispobj value, unsigned long index) {
#ifdef SBCL_IOS_IMAGE
    ios_image_require_writable(native_pointer(code) + index, N_WORD_BYTES);
#endif
    /* It is better not to the touch a card mark if the object is off-heap,
     * though it's not terribly important any more */
    if (find_page_index((void*)code) >= 0) {
        sigset_t mask;
        // Disallow GC in between setting the WRITTEN flag and doing the assigmment
        block_blockable_signals(&mask);
        THREAD_JIT_WP(0);

        gc_card_mark[addr_to_card_index(code)] = CARD_MARKED;
        SET_WRITTEN_FLAG(native_pointer(code));
        native_pointer(code)[index] = value;

        THREAD_JIT_WP(1);
        thread_sigmask(SIG_SETMASK, &mask, 0);
    } else { // Off-heap code objects can't be executed (or GC'd)
             // umm, so why do they exist? I wish I could remember...
        SET_WRITTEN_FLAG(native_pointer(code));
        native_pointer(code)[index] = value;
    }
}


void
os_flush_icache(os_vm_address_t address, os_vm_size_t length)
{
#ifdef LISP_FEATURE_IOS
    sys_icache_invalidate(address, length);
#else
    os_vm_address_t end_address
        = (os_vm_address_t)(((uintptr_t) address) + length);
    __clear_cache(address, end_address);
#endif
}

void
sigill_handler(int signal, siginfo_t *siginfo, os_context_t *context) {
    int esr;
    if (siginfo->si_code == ILL_ILLTRP &&
        ((esr = context->uc_mcontext->__es.__esr)>>26 & 0x3f) == 0x2C) {
        int code = 0;
        if (esr & 1 << 4) {
            code = FPE_FLTRES;
        }
        else if (esr & 1 << 3) {
            code = FPE_FLTUND;
        } else if (esr & 1 << 2) {
            code = FPE_FLTOVF;
        } else if (esr & 1 << 1) {
            code = FPE_FLTDIV;
        } else if (esr & 1) {
            code = FPE_FLTINV;
        }
/*        if (esr & 1 << 7) {
          Input Denormal Floating-point exception trapped bit.
          No FPE_ constant for it.
        }
*/
        siginfo->si_code = code;
        return interrupt_handle_now(SIGFPE, siginfo, context);
    }

    fake_foreign_function_call(context);
    lose("Unhandled SIGILL at %p.", (void*)OS_CONTEXT_PC(context));
}
