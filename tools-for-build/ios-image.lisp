;;;; Export an ARM64 iOS core's instructions without relocating its Lisp objects.
;;;; This software is part of SBCL. See the README and COPYING files for details.

(load (merge-pathnames "editcore.lisp" *load-pathname*))

(in-package "SB-EDITCORE")

(defstruct ios-code
  address
  boxed-size
  text-size
  file-offset
  instructions
  instruction-ranges
  functions
  jump-table-size
  labels
  edits)

(defstruct ios-image
  spacemap
  code
  linkage-base
  linkage-symbols
  (slot-indices (make-hash-table :test 'equal))
  (slots (make-array 0 :adjustable t :fill-pointer 0))
  (veneers (make-hash-table)))

(defun ios-text-start (code)
  (+ (ios-code-address code) (ios-code-boxed-size code)))

(defun ios-text-end (code)
  (+ (ios-text-start code) (ios-code-text-size code)))

(defun ios-instruction-ranges (code addr model)
  (let ((space (core-spacemap model))
        (start (+ addr (* (code-header-words code) n-word-bytes)))
        (info (%code-debug-info code)))
    (if (plusp (code-n-entries code))
        (loop for (begin . end) in (get-text-ranges code model)
              when (integerp begin)
                collect (cons (+ start begin (* simple-fun-insts-offset n-word-bytes))
                              (+ start end)))
        (let ((table (if (listp info) (car (translate info space)) info)))
          (sort (loop for entry in (target-hash-table-alist table space)
                      for offsets = (translate (undescriptorize (cdr entry)) space)
                      for begin = (car offsets)
                      for inclusive-end = (car (translate (cdr offsets) space))
                      collect (cons (+ start begin) (+ start (1+ inclusive-end))))
                #'< :key #'car)))))

(defun collect-ios-image-code (spacemap model file-offset)
  (let ((objects (make-array 0 :adjustable t :fill-pointer 0)))
    (flet ((collect-code (code address space)
             (let ((boxed-size (* (code-header-words code) n-word-bytes)))
               (unless (zerop boxed-size)
                 (vector-push-extend
                  (make-ios-code
                   :address address
                   :boxed-size boxed-size
                   :text-size (%code-text-size code)
                   :file-offset (+ file-offset (* (1+ (space-data-page space)) +backend-page-bytes+)
                                   (- address (space-addr space)) boxed-size)
                   :instructions (code-instructions code)
                   :instruction-ranges (ios-instruction-ranges code address model)
                   :jump-table-size (* (code-jump-table-words code) n-word-bytes)
                   :functions (loop for i below (code-n-entries code)
                                    collect (+ address boxed-size (%code-fun-offset code i))))
                  objects)))))
      (dolist (id (list read-only-core-space-id static-core-space-id))
        (let* ((space (get-space id spacemap))
               (physical (sap-int (space-physaddr space spacemap))))
          (walk-target-space
           (lambda (object widetag size)
             (declare (ignore size))
             (when (= widetag code-header-widetag)
               (collect-code object
                             (+ (space-addr space) (- (get-lisp-obj-address object)
                                                      other-pointer-lowtag physical))
                             space)))
           id spacemap)))
      (let ((space (get-space dynamic-core-space-id spacemap)))
        (walk-dynamic-space
         :code spacemap
         (lambda (object address size large)
           (declare (ignore size large))
           (cond ((code-component-p object) (collect-code object (sap-int address) space))
                 (t (error "Unsupported callable layout in code space at ~X" (sap-int address))))))))
    (sort objects #'< :key #'ios-code-address)))

(defun ios-code-at (image pc)
  (let* ((code (ios-image-code image))
         (lo 0)
         (hi (length code)))
    (loop while (< lo hi)
          for mid = (floor (+ lo hi) 2)
          for object = (aref code mid)
          do (cond ((< pc (ios-code-address object)) (setq hi mid))
                   ((>= pc (ios-text-end object)) (setq lo (1+ mid)))
                   (t (return object))))))

(defun ios-text-p (image pc)
  (let ((code (ios-code-at image pc)))
    (and code (<= (ios-text-start code) pc) (zerop (logand pc 3)))))

(defun ios-space-p (image address)
  (some (lambda (space) (<= (space-addr space) address (1- (space-end space))))
        (cdr (ios-image-spacemap image))))

(defun ios-foreign-index (image address data-p)
  (let* ((offset (- address (ios-image-linkage-base image)))
         (index (sb-vm::alien-linkage-index-from-addr
                 (+ sb-vm:alien-linkage-space-start offset)))
         (symbols (ios-image-linkage-symbols image)))
    (when (and (<= 0 offset) (< index (length symbols))
               (= offset (sb-vm::alien-linkage-element-offset index data-p)))
      index)))

(defun ios-slot (image kind value)
  (let ((key (cons kind value)))
    (or (gethash key (ios-image-slot-indices image))
        (setf (gethash key (ios-image-slot-indices image))
              (vector-push-extend key (ios-image-slots image))))))

(defun ios-foreign-veneer (image index)
  (setf (gethash index (ios-image-veneers image))
        (ios-slot image :alien-cell index))
  index)

(defun ios-mark-pc (image target)
  (let ((code (ios-code-at image target)))
    (unless (and code (<= (ios-text-start code) target) (zerop (logand target 3)))
      (error "Address ~X is outside signed image instructions" target))
    (pushnew target (ios-code-labels code)))
  target)

(defun ios-boxed-load (sap offset pc limit start)
  (when (<= (+ pc 12) limit)
    (let* ((adr (sap-ref-32 sap offset))
           (add (sap-ref-32 sap (+ offset 4)))
           (load (sap-ref-32 sap (+ offset 8)))
           (reg (ldb (byte 5 0) adr))
           (registers (logior reg (ash reg 5))))
      (when (and (= (logand adr #x9F000000) #x10000000)
                 (= (logand add #xBFC00000) #x91400000)
                 (= (logand add #x3FF) registers)
                 (= load (logior #xF9400000 registers)))
        (let* ((imm (logior (ldb (byte 2 29) adr) (ash (ldb (byte 19 5) adr) 2)))
               (shifted (ash (ldb (byte 12 10) add) 12))
               (target (+ pc (sign-extend imm 21)
                          (if (logbitp 30 add) (- shifted) shifted))))
          (when (< target start)
            (values target reg)))))))

(defun ios-literal-target (word pc)
  (+ pc (ash (sign-extend (ldb (byte 19 5) word) 19) 2)))

(defun ios-adr-target (word pc)
  (+ pc (sign-extend
         (logior (ldb (byte 2 29) word) (ash (ldb (byte 19 5) word) 2))
         21)))

(defun ios-scan-code (image code)
  (let* ((sap (ios-code-instructions code))
         (start (ios-text-start code))
         (end (ios-text-end code))
         (first (caar (ios-code-instruction-ranges code)))
         (removed-literals (make-hash-table)))
    (labels ((add (pc size kind &rest args)
               (push (list* pc size kind args) (ios-code-edits code))
               size)
             (stub (pc reg kind value &optional indirect)
               (ios-mark-pc image (+ pc 4))
               (add pc 4 :stub reg (ios-slot image kind value) indirect))
             (unsupported (pc target)
               (error "Unsupported ARM64 image reference at ~X to ~X" pc target))
             (scan (pc limit &aux (offset (- pc start)) (word (sap-ref-32 sap offset))
                                  (reg (ldb (byte 5 0) word)))
               ;; SBCL's BRK error instructions can be followed by varints.
               ;; Preserve those payload bytes without decoding them as code.
               (when (= (logand word #xFFE0001F) #xD4200000)
                 (let ((trap (ldb (byte 8 5) word)))
                   (when (or (>= trap sb-vm:error-trap) (= trap sb-vm:cerror-trap))
                     (return-from scan
                       (align-up
                        (+ 4 (if (= trap sb-vm:cerror-trap) 1 0)
                           (nth-value 1 (sb-arm64-asm::snarf-error-junk sap (+ offset 4) trap t)))
                        4)))))
               (multiple-value-bind (boxed boxed-register) (ios-boxed-load sap offset pc limit start)
                 (cond
                   (boxed
                    (unless (and (<= (+ (ios-code-address code) (* 2 n-word-bytes)) boxed)
                                 (zerop (rem boxed n-word-bytes)))
                      (unsupported pc boxed))
                    (add pc 12 :boxed boxed-register (ios-slot image :core boxed)))
                   ((= (logand word #x7C000000) #x14000000)
                    (let ((target (+ pc (ash (sign-extend (ldb (byte 26 0) word) 26) 2))))
                      (unless (<= start target (1- end))
                        (let ((index (ios-foreign-index image target nil)))
                          (if index
                              (add pc 4 :branch (logbitp 31 word) :foreign
                                   (ios-foreign-veneer image index))
                              (if (ios-text-p image target)
                                  (add pc 4 :branch (logbitp 31 word) :text (ios-mark-pc image target))
                                  (unsupported pc target)))))))
                   ((= (logand word #x3B000000) #x18000000)
                    (let ((target (ios-literal-target word pc)))
                      (cond
                        ((not (<= start target (1- end)))
                         (let ((index (ios-foreign-index image target t)))
                           (if (and index (= (ldb (byte 8 24) word) #x58))
                               (stub pc reg :alien-cell index t)
                               (unsupported pc target))))
                        ((and (= (ldb (byte 8 24) word) #x58)
                              (<= (+ start n-word-bytes) target (- first n-word-bytes))
                              (zerop (rem target n-word-bytes)))
                         (let* ((value (sap-ref-word sap (- target start)))
                                (index (ios-foreign-index image value nil))
                                (data-index (ios-foreign-index image value t))
                                (size
                                 (cond (index
                                        (stub pc reg :foreign (ios-foreign-veneer image index)))
                                       (data-index (stub pc reg :alien-cell data-index))
                                       ((ios-text-p image value)
                                        (stub pc reg :text (ios-mark-pc image value)))
                                       ((ios-space-p image value) (stub pc reg :core value)))))
                           (when size
                             (setf (gethash target removed-literals) t)
                             size))))))
                   ((= (logand word #x9F000000) #x10000000)
                    (let* ((target (ios-adr-target word pc))
                           (function (- target fun-pointer-lowtag)))
                      (cond
                        ((or (memq function (ios-code-functions code))
                             (<= (+ start n-word-bytes) target
                                 (1- (+ start (ios-code-jump-table-size code)))))
                         (stub pc reg :core target))
                        ((not (<= start target (1- end)))
                         (let ((index (ios-foreign-index image target nil)))
                           (if index
                               (stub pc reg :foreign (ios-foreign-veneer image index))
                               (unsupported pc target)))))))
                   ((= (logand word #x9F000000) #x90000000)
                    (unsupported pc :adrp))))))
      (dolist (range (ios-code-instruction-ranges code))
        (loop with pc = (car range) while (< pc (cdr range))
              do (incf pc (or (scan pc (cdr range)) 4))))
      ;; The canonical image retains the raw entries. The linked copy keeps
      ;; their space so instruction-relative displacements stay the same.
      (dolist (function (ios-code-functions code))
        (add function (* simple-fun-insts-offset n-word-bytes) :zero))
      (loop for addr from (+ start n-word-bytes)
            below (+ start (ios-code-jump-table-size code)) by n-word-bytes
            do (setf (gethash addr removed-literals) t))
      (maphash (lambda (addr value)
                 (declare (ignore value))
                 (add addr n-word-bytes :zero))
               removed-literals))
    (setf (ios-code-edits code) (sort (ios-code-edits code) #'< :key #'car))))

(defun ios-emit-slot-load (output reg slot indirect)
  (format output " adrp x~D, Lslot~D@PAGE~% ldr x~D, [x~D, Lslot~D@PAGEOFF]~%"
          reg slot reg reg slot)
  (when indirect (format output " ldr x~D, [x~D]~%" reg reg)))

(defun ios-emit-code (output code core-path)
  (let* ((start (ios-text-start code))
         (pc start)
         (edits (ios-code-edits code))
         (labels (sort (ios-code-labels code) #'<)))
    (format output " .p2align 4~%")
    (unless (zerop (rem start 16))
      (format output " .zero ~D~%" (rem start 16)))
    (format output "Lcode~X:~%" (ios-code-address code))
    (labels ((bytes (end)
               (when (> end pc)
                 (format output " .incbin ~S, ~D, ~D~%"
                         core-path (+ (ios-code-file-offset code) (- pc start)) (- end pc))
                 (setq pc end))))
      (loop while (or edits labels)
            for address = (if (and edits labels)
                              (min (caar edits) (car labels))
                              (or (caar edits) (car labels)))
            do (unless (<= pc address (ios-text-end code))
                 (error "Overlapping signed image instructions at ~X" address))
               (bytes address)
               (when (eql address (car labels))
                 (format output "Lpc~X:~%" (pop labels)))
               (when (eql address (caar edits))
                 (destructuring-bind (start size kind &rest args) (pop edits)
                   (apply #'ios-emit-edit output start size kind args)
                   (incf pc size))))
      (bytes (ios-text-end code)))))

(defun ios-emit-edit (output pc size kind &rest args)
  (ecase kind
    (:zero (format output " .zero ~D~%" size))
    (:boxed (ios-emit-slot-load output (first args) (second args) t))
    (:stub (format output " b Lstub~X~%" pc))
    (:branch
     (destructuring-bind (linkp target-kind target) args
       (format output " ~A ~A~X~%" (if linkp "bl" "b")
               (ecase target-kind (:foreign "Lforeign") (:text "Lpc"))
               target)))))

(defun ios-core-sha256 (core-path)
  (let* ((line (with-output-to-string (out)
                 (let ((process (run-program "/usr/bin/shasum" (list "-a" "256" core-path)
                                             :output out :wait t)))
                   (unless (eql (process-exit-code process) 0)
                     (error "Could not digest ~A" core-path)))))
         (digest (subseq line 0 64)))
    (loop for i from 0 below 64 by 2 collect (parse-integer digest :start i :end (+ i 2)
                                                            :radix 16))))

(defun ios-emit-image (output image core-path initfun entry)
  (let ((code (ios-image-code image))
        (slots (ios-image-slots image))
        (digest (ios-core-sha256 core-path)))
    ;; The same file is assembled for each iOS SDK, and the target compiler
    ;; selects the platform word, as it does for the runtime's check.
    (format output "#include <TargetConditionals.h>
#if TARGET_OS_SIMULATOR
#define SBCL_IMAGE_PLATFORM 2
#else
#define SBCL_IMAGE_PLATFORM 1
#endif~%
 .section __TEXT,__sbcl_image,regular,pure_instructions~%
 .globl _sbcl_image_text_start, _sbcl_image_text_end~%
 .p2align 4~%_sbcl_image_text_start:~%")
    (loop for object across code do (ios-emit-code output object core-path))
    (format output " .globl _sbcl_image_initial_entry~%
 .set _sbcl_image_initial_entry, Lpc~X~%" entry)
    (loop for (index . slot) in
          (sort (loop for index being the hash-keys of (ios-image-veneers image) using (hash-value slot)
                      collect (cons index slot)) #'< :key #'car)
          do (format output "Lforeign~X:~%" index)
             (ios-emit-slot-load output 17 slot t)
             (format output " br x17~%"))
    (loop for object across code do
      (dolist (edit (ios-code-edits object))
        (when (eq (third edit) :stub)
          (destructuring-bind (pc size kind reg slot indirect) edit
            (declare (ignore kind))
            (format output "Lstub~X:~%" pc)
            (ios-emit-slot-load output reg slot indirect)
            (format output " b Lpc~X~%" (+ pc size))))))
    (format output "_sbcl_image_text_end:~%
 .section __DATA,__sbcl_slots,regular~% .p2align 3~%
 .globl _sbcl_image_slots_start, _sbcl_image_slots_end~%_sbcl_image_slots_start:~%")
    (dotimes (i (length slots))
      (format output "Lslot~D: .quad 0~%" i))
    (format output "_sbcl_image_slots_end:~%
 .section __TEXT,__sbcl_map,regular~% .p2align 3~%
 .globl _sbcl_image_map_start, _sbcl_image_map_end~%_sbcl_image_map_start:~%
 .quad 1, SBCL_IMAGE_PLATFORM, ~D, ~D, 0x~X, Lpc~X - _sbcl_image_text_start~%
 .byte ~{~D~^, ~}~%" (length code) (length slots) initfun entry digest)
    (loop for object across code do
      (format output " .quad 0x~X, 0x~X, Lcode~X - _sbcl_image_text_start, ~D~%"
              (ios-code-address object) (ios-text-start object) (ios-code-address object)
              (ios-code-text-size object)))
    (loop for (kind . value) across slots do
      (format output " .quad ~D, ~A~%"
              (ecase kind (:core 1) (:text 2) (:alien-cell 3) (:foreign 4))
              (ecase kind
                ((:core :alien-cell) (format nil "0x~X" value))
                (:text (format nil "Lpc~X - _sbcl_image_text_start" value))
                (:foreign (format nil "Lforeign~X - _sbcl_image_text_start" value)))))
    (format output "_sbcl_image_map_end:~%")
    (format t "~D code objects, ~D data slots, ~D boxed loads, initial function 0x~X~%"
            (length code) (length slots)
            (loop for object across code sum (count :boxed (ios-code-edits object) :key #'third))
            initfun)))

(defun export-ios-image (core-path data-path assembly-path)
  (with-open-file (input core-path :element-type '(unsigned-byte 8))
    (let* ((header (make-array +backend-page-bytes+ :element-type '(unsigned-byte 8)))
           (offset (read-core-header input header))
           (core (parse-core-header input header offset))
           (spaces (sort (copy-list (core-header-space-list core)) #'> :key #'space-addr)))
      (with-mapped-core (sap offset (core-header-total-npages core) input)
        (let* ((spacemap (cons sap spaces))
               (features (detect-target-features spacemap))
               (initfun (aref (core-header-initfun core) 3))
               (entry (sap-ref-word (int-sap (translate-ptr (- initfun fun-pointer-lowtag) spacemap))
                                    n-word-bytes))
               (model (make-core spacemap (make-bounds 0 0) (make-bounds 0 0)))
               (image (make-ios-image :spacemap spacemap
                        :code (collect-ios-image-code spacemap model offset)
                        :linkage-base (- (space-addr (get-space static-core-space-id spacemap))
                                         alien-linkage-space-size)
                        :linkage-symbols (core-alien-linkage-symbols model))))
          (unless (and (member :ios-image features) (member :arm64 features))
            (error "An ARM64 iOS staging core is required"))
          (ios-mark-pc image entry)
          (loop for code across (ios-image-code image) do (ios-scan-code image code))
          (file-position input 0)
          (with-open-file (data data-path :direction :output :if-exists :error
                                         :element-type '(unsigned-byte 8))
            (copy-bytes input data (file-length input)))
          (with-open-file (output assembly-path :direction :output :if-exists :error)
            (ios-emit-image output image (native-namestring (truename data-path))
                            initfun entry)))))))

(destructuring-bind (program &optional input data assembly) *posix-argv*
  (declare (ignore program))
  (unless (and input data assembly)
    (error "Usage: ios-image.lisp STAGED.core IMAGE.core IMAGE.S"))
  (export-ios-image input data assembly))
