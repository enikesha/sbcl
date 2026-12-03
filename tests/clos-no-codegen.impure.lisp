;;;; Code generation forbidden: the guard in ALLOCATE-CODE-OBJECT, PCL's
;;;; fallbacks that never compile, and SB-EXT:PRECOMPUTE-CLOS.

;;;; This software is part of the SBCL system. See the README file for
;;;; more information.
;;;;
;;;; This software is in the public domain and is provided with
;;;; absolutely no warranty. See the COPYING and CREDITS files for
;;;; more information.

;;; Typed slots are checked only in classes defined under safety 3.
(proclaim '(optimize (safety 3)))

(defpackage "CLOS-NO-CODEGEN"
  (:use "CL" "TEST-UTIL" "ASSERTOID"))

(in-package "CLOS-NO-CODEGEN")

(defun code-allocations () sb-vm::*code-alloc-count*)

(defmacro forbidden (&body body)
  "Run BODY with code generation forbidden. Return its values, and fail
if it allocated a code object."
  (let ((before (gensym)))
    `(let ((,before (code-allocations)))
       (multiple-value-prog1 (let ((sb-ext:*allow-code-generation* nil)) ,@body)
         (assert (= ,before (code-allocations)))))))

(defmacro fallbacks (&body body)
  "The number of CLOS fallbacks BODY installed."
  (let ((before (gensym)))
    `(let ((,before (sb-ext:clos-fallback-count)))
       ,@body
       (- (sb-ext:clos-fallback-count) ,before))))

;;;; The guard

(defvar *fasl*
  (let ((source (scratch-file-name "lisp")))
    (with-open-file (stream source :direction :output)
      (write '(defun clos-no-codegen::from-fasl () :loaded) :stream stream))
    (prog1 (compile-file source :output-file (scratch-file-name "fasl"))
      (delete-file source))))

(with-test (:name (:code-generation-forbidden :compile :eval :load))
  (flet ((refused (thunk)
           (let ((before (code-allocations)))
             (assert-error (let ((sb-ext:*allow-code-generation* nil)) (funcall thunk))
                           sb-ext:code-generation-forbidden)
             (assert (= before (code-allocations))))))
    (refused (lambda () (compile nil '(lambda (x) (* x 2)))))
    (refused (lambda ()
               (let ((sb-ext:*evaluator-mode* :compile))
                 (eval '(let ((x 21)) (flet ((f () (* x 2))) (f)))))))
    (refused (lambda () (load *fasl*))))
  ;; Each works again once the switch is back on.
  (assert (= 42 (funcall (compile nil '(lambda (x) (* x 2))) 21)))
  (let ((sb-ext:*evaluator-mode* :compile))
    (assert (= 42 (eval '(let ((x 21)) (flet ((f () (* x 2))) (f)))))))
  (load *fasl*)
  (assert (eq :loaded (funcall 'from-fasl)))
  (delete-file *fasl*))

(with-test (:name (:code-generation-forbidden :report))
  (assert (search "Code generation is forbidden"
                  (princ-to-string (make-condition 'sb-ext:code-generation-forbidden)))))

;;;; The model
;;;
;;; The same model is defined in several packages, so that one copy
;;; runs on compiled CLOS code and another on the fallbacks.

(defparameter *model* "
(defvar *log* '())
(defun note (x) (push x *log*))

(defclass item ()
  ((id :initarg :id :reader id :type integer)
   (tags :initarg :tags :initform '() :accessor tags :type list)
   (count :allocation :class :initform 0 :accessor item-count)))
(defclass task (item)
  ((title :initarg :title :accessor title :type string)
   (done :initarg :done :initform nil :accessor done)))
(defclass urgent (task)
  ((deadline :initarg :deadline :initform 0 :accessor deadline)))
(defclass note-item (item)
  ((body :initarg :body :initform \"\" :accessor body)))
(defstruct point x y)

(defmethod initialize-instance :after ((i item) &key)
  (incf (item-count i))
  (note (list :initialize (id i))))
(defmethod shared-initialize :before ((x task) slots &key title)
  (declare (ignore slots))
  (when (and title (stringp title) (zerop (length title)))
    (error \"An empty title.\")))

(defun make-task (id title) (make-instance 'task :id id :title title))
(defun make-urgent (id) (make-instance 'urgent :id id :title \"u\" :deadline 3))
(defun make-urgent-tagged (id) (make-instance 'urgent :id id :title \"t\" :tags '(:new)))
(defun make-note (id) (make-instance 'note-item :id id :body \"b\"))
(defun make-dynamic (class &rest initargs) (apply #'make-instance class initargs))

;;; The standard method combination with &KEY.
(defgeneric show (x &key verbose))
(defmethod show ((x item) &key verbose) (note :item) (list :item (id x) verbose))
(defmethod show ((x task) &key verbose) (declare (ignore verbose)) (note :task) (cons :task (call-next-method)))
(defmethod show ((x urgent) &key (verbose :urgent))
  (note :urgent)
  (cons :urgent (call-next-method x :verbose verbose)))
(defmethod show :before ((x item) &key verbose) (declare (ignore verbose)) (note :before-item))
(defmethod show :before ((x task) &key verbose) (declare (ignore verbose)) (note :before-task))
(defmethod show :after ((x item) &key verbose) (declare (ignore verbose)) (note :after-item))
(defmethod show :after ((x urgent) &key verbose) (declare (ignore verbose)) (note :after-urgent))
(defmethod show :around ((x task) &key verbose)
  (declare (ignore verbose))
  (note :around-task)
  (list :around (call-next-method)))

;;; Short-form method combinations.
(defgeneric weight (x) (:method-combination +))
(defmethod weight + ((x item)) 1)
(defmethod weight + ((x task)) 2)
(defmethod weight + ((x urgent)) 10)
(defmethod weight :around ((x urgent)) (* 2 (call-next-method)))
(defgeneric kinds (x) (:method-combination list))
(defmethod kinds list ((x item)) :item)
(defmethod kinds list ((x task)) :task)
(defgeneric valid-p (x) (:method-combination and))
(defmethod valid-p and ((x item)) (note :valid-item) (integerp (id x)))
(defmethod valid-p and ((x task)) (note :valid-task) (plusp (length (title x))))
(defgeneric touch (x) (:method-combination progn))
(defmethod touch progn ((x item)) (note :touch-item))
(defmethod touch progn ((x task)) (note :touch-task))

;;; Dispatch on one, two and three arguments, EQL specializers,
;;; built-in classes and a structure class.
(defgeneric classify (x))
(defmethod classify ((x integer)) :integer)
(defmethod classify ((x string)) :string)
(defmethod classify ((x symbol)) :symbol)
(defmethod classify ((x (eql :special))) (list :special (call-next-method)))
(defmethod classify ((x point)) :point)
(defmethod classify ((x item)) :item)
(defmethod classify ((x t)) :other)
(defgeneric combine (a b))
(defmethod combine ((a task) (b item)) :task-item)
(defmethod combine ((a item) (b task)) :item-task)
(defmethod combine ((a item) (b item)) :item-item)
(defmethod combine ((a integer) (b point)) :integer-point)
(defmethod combine (a b) (list :other (classify a) (classify b)))
(defgeneric triple (a b c))
(defmethod triple ((a item) (b (eql :x)) (c integer)) (list :item-x c))
(defmethod triple ((a task) b (c string)) (list :task (classify b) c))
(defmethod triple (a b c) (list :default (classify a) (classify b) (classify c)))

(defun outcome (thunk)
  \"THUNK's values, or the type of the error it signals.\"
  (handler-case (multiple-value-list (funcall thunk))
    (error (e) (list :error (type-of e)))))

(defun instance-data (x)
  (list (type-of x) (id x) (tags x) (integerp (item-count x))
        (if (typep x 'task) (list (title x) (done x)) (body x))))

(defun make-all ()
  (list (make-task 1 \"a\") (make-urgent 2) (make-urgent-tagged 3) (make-note 4)))

(defun construct ()
  (list (mapcar #'instance-data (make-all))
        (instance-data (make-dynamic 'task :id 5 :title \"d\"))
        (instance-data (make-dynamic 'note-item :id 6))
        (outcome (lambda () (make-task 7 \"\")))
        (outcome (lambda () (make-task 8 :not-a-string)))
        (outcome (lambda () (make-dynamic 'task :id \"nine\" :title \"x\")))
        (outcome (lambda () (make-dynamic 'task :id 10 :bogus 1)))))

(defun combinations ()
  (let ((items (make-all)))
    (list (mapcar #'show items)
          (mapcar (lambda (x) (show x :verbose t)) items)
          (outcome (lambda () (show (first items) :bogus 1)))
          (outcome (lambda () (show (first items) :verbose)))
          (show (first items) :bogus 1 :allow-other-keys t)
          (mapcar #'weight items)
          (mapcar #'kinds items)
          (mapcar #'valid-p items)
          (mapcar #'touch items))))

(defun dispatch ()
  (let* ((items (make-all))
         (point (make-point :x 1 :y 2))
         (values (list* 1 \"s\" 'sym :special :other point 1.5 '(1) #\\c items)))
    (list (mapcar #'classify values)
          (loop for a in values collect (loop for b in values collect (combine a b)))
          (loop for a in values
                collect (loop for b in (list :x :y 1 \"s\")
                              collect (loop for c in (list 1 \"s\" :z)
                                            collect (triple a b c)))))))

(defun exercise ()
  (let ((*log* '()))
    (list (construct) (combinations) (dispatch) (reverse *log*))))
")

(defun define-model (package-name)
  "Compile and load the model in a new package, as a file is: its
definitions are top-level forms."
  (let ((*package* (make-package package-name :use '("CL")))
        (source (scratch-file-name "lisp")))
    (with-open-file (stream source :direction :output)
      (write-string *model* stream))
    (let ((fasl (compile-file source :output-file (scratch-file-name "fasl"))))
      (load fasl)
      (delete-file fasl))
    (delete-file source)
    *package*))

(defun model-function (package name)
  (fdefinition (find-symbol name package)))

(defun model-classes (package)
  (mapcar (lambda (name) (find-class (find-symbol name package)))
          '("ITEM" "TASK" "URGENT" "NOTE-ITEM")))

(defvar *compiled* (define-model "CLOS-NO-CODEGEN-COMPILED"))
(defvar *fallback* (define-model "CLOS-NO-CODEGEN-FALLBACK"))
(defvar *precomputed* (define-model "CLOS-NO-CODEGEN-PRECOMPUTED"))

;;; The results with compiled CLOS code, run twice so that every path
;;; has been compiled.
(defvar *expected*
  (progn (funcall (model-function *compiled* "EXERCISE"))
         (funcall (model-function *compiled* "EXERCISE"))))

;;; The copies' results differ only in their symbols' packages.
(defun same-result-p (a b)
  (labels ((normal (x)
             (typecase x
               (cons (cons (normal (car x)) (normal (cdr x))))
               ((and symbol (not keyword) (not null) (not (eql t)))
                (if (member (symbol-package x) (list *compiled* *fallback* *precomputed*))
                    (symbol-name x)
                    x))
               (t x))))
    (equal (normal a) (normal b))))

(defun section (result name)
  (ecase name (:construct (first result)) (:combinations (second result))
    (:dispatch (third result)) (:log (fourth result))))

;;;; The fallbacks

(defvar *first-fallback-run*)

(with-test (:name (:clos-fallback :results))
  (let ((count (fallbacks
                 (setf *first-fallback-run*
                       (forbidden (funcall (model-function *fallback* "EXERCISE")))))))
    (assert (plusp count)))
  (dolist (name '(:construct :combinations :dispatch :log))
    (assert (same-result-p (section *expected* name) (section *first-fallback-run* name))))
  ;; Again: the installed fallbacks are reused.
  (assert (zerop (fallbacks
                   (assert (same-result-p
                            *expected*
                            (forbidden (funcall (model-function *fallback* "EXERCISE")))))))))

(with-test (:name (:clos-fallback :constructors))
  (let ((make (model-function *fallback* "MAKE-NOTE"))
        (ctor-of (lambda (function-name)
                   (loop for ctor being the hash-values of sb-pcl::*all-ctors*
                         when (eq (sb-pcl::ctor-class-or-name ctor)
                                  (find-symbol function-name *fallback*))
                           collect (sb-pcl::ctor-state ctor)))))
    (forbidden (funcall make 1))
    (assert (equal '(sb-pcl::fallback) (funcall ctor-of "NOTE-ITEM")))
    ;; A new call site makes a new constructor: one fallback.
    (let ((site (compile nil `(lambda (id)
                                (make-instance ',(find-symbol "NOTE-ITEM" *fallback*)
                                               :id id :tags '(:a))))))
      (assert (= 1 (fallbacks (forbidden (funcall site 2)))))
      (assert (zerop (fallbacks (forbidden (funcall site 3)))))
      (assert (equal '(sb-pcl::fallback sb-pcl::fallback) (funcall ctor-of "NOTE-ITEM"))))))

(with-test (:name (:clos-fallback :dispatch-growth))
  ;; New classes and EQL values grow the caches under forbidden generation.
  (let* ((classify (model-function *fallback* "CLASSIFY"))
         (combine (model-function *fallback* "COMBINE"))
         (values (list 2 "t" 'other (make-hash-table) (make-array 3) 1/2 #c(1 2)
                       (make-pathname :name "p") *standard-output* :special)))
    (forbidden
      (assert (same-result-p (mapcar (model-function *compiled* "CLASSIFY") values)
                             (mapcar classify values)))
      (assert (same-result-p (loop for a in values collect (loop for b in values
                                                         collect (funcall (model-function *compiled* "COMBINE") a b)))
                     (loop for a in values collect (loop for b in values
                                                         collect (funcall combine a b))))))
    (assert (zerop (fallbacks (forbidden (mapcar classify values)))))))

(with-test (:name (:clos-fallback :allowed-again))
  ;; With generation allowed again, new paths compile as before.
  (let ((before (code-allocations))
        (site (compile nil `(lambda (id)
                              (make-instance ',(find-symbol "TASK" *fallback*)
                                             :id id :title "c" :done t)))))
    (funcall site 1)
    (assert (< before (code-allocations)))))

;;;; Each fallback site
;;;
;;; The model's shapes are common enough that SBCL's build has compiled
;;; their dfun constructors and secondary dispatch generators, and the
;;; compiled copy has made the typecheckers for its slot types. These
;;; shapes and types are new, so each site has to install a fallback.

(defun call-with-fallback-sites (thunk)
  "Call THUNK, and return the PCL functions that installed fallbacks."
  (let ((sites '()))
    (sb-int:encapsulate 'sb-pcl::note-clos-fallback 'sites
      (lambda (function)
        (block nil
          (sb-debug:map-backtrace
           (lambda (frame)
             (let ((name (sb-di:debug-fun-name (sb-di:frame-debug-fun frame))))
               (when (and (symbolp name)
                          (eq (symbol-package name) (find-package "SB-PCL"))
                          (not (eq name 'sb-pcl::note-clos-fallback)))
                 (pushnew name sites)
                 (return))))))
        (funcall function)))
    (unwind-protect (funcall thunk)
      (sb-int:unencapsulate 'sb-pcl::note-clos-fallback 'sites))
    sites))

(defmacro fallback-sites (&body body)
  `(call-with-fallback-sites (lambda () ,@body)))

(defclass site-a () ((n :initarg :n :type (integer 0 41) :accessor site-n)))
(defclass site-b (site-a) ())
(defclass site-c (site-a) ())
(defun make-site-c (n) (make-instance 'site-c :n n))

;;; Four dispatched arguments: a caching dfun with no constructor yet.
(defgeneric site-four (w x y z))
(defmethod site-four ((w site-a) (x site-a) (y site-a) (z site-a)) :aaaa)
(defmethod site-four ((w site-b) (x site-a) (y site-c) (z site-a))
  (list :baca (call-next-method)))

;;; EQL specializers on both arguments: a discrimination net.
(defgeneric site-eql (x y))
(defmethod site-eql ((x (eql 1)) (y (eql 2))) :one-two)
(defmethod site-eql ((x (eql 1)) (y integer)) :one-integer)
(defmethod site-eql ((x integer) (y (eql 3))) :integer-three)
(defmethod site-eql (x y) (list x y))

(with-test (:name (:clos-fallback :sites))
  (let ((b nil) (c nil))
    (assert (equal '(sb-pcl::generate-slotd-typecheck sb-pcl::install-fallback-constructor)
                   (sort (fallback-sites
                           (forbidden
                             (setf b (make-instance 'site-b :n 1)
                                   c (make-site-c 2))
                             (assert-error (make-instance 'site-b :n 99) type-error)
                             (assert-error (setf (site-n b) 100) type-error)
                             (assert (= 1 (site-n b)))))
                         #'string< :key #'symbol-name)))
    (assert (member 'sb-pcl::ensure-closure-dfun-constructor
                    (fallback-sites
                      (forbidden
                        (assert (equal '(:baca :aaaa) (site-four b b c b)))
                        (assert (eq :aaaa (site-four c c c c)))
                        (assert (eq :aaaa (site-four b b b b)))))))
    (assert (member 'sb-pcl::fallback-secondary-dispatch-function
                    (fallback-sites
                      (forbidden
                        (assert (equal '((:one-integer :one-two :one-integer :one-integer)
                                         ((2 1) (2 2) :integer-three (2 4))
                                         ((:a 1) (:a 2) (:a 3) (:a 4)))
                                       (loop for x in '(1 2 :a)
                                             collect (loop for y in '(1 2 3 4)
                                                           collect (site-eql x y)))))))))
    ;; Again: nothing new.
    (assert (null (fallback-sites
                    (forbidden
                      (make-site-c 3)
                      (site-four b b c b)
                      (site-eql 1 3)))))))

;;; The CALL-NEXT-METHOD argument checker is disabled in
;;; %CHECK-CNM-ARGS, so its fallback is reached by calling one directly.
;;; It returns NIL when the next methods' arguments select the same
;;; methods, and the two sets of methods otherwise. Its methods aren't
;;; named by symbols: the fallback's frame is CALL-NO-APPLICABLE-METHOD.
(with-test (:name (:clos-fallback :cnm-args-checker))
  (let* ((lambda-list (append (loop repeat 8 collect (gensym)) '(&rest rest)))
         (checker (make-instance 'sb-pcl::cnm-args-checker
                                 :name nil :lambda-list lambda-list
                                 :generic-function #'site-four))
         (b (make-instance 'site-b :n 1))
         (c (make-instance 'site-c :n 2)))
    (assert (member 'sb-pcl::call-no-applicable-method
                    (fallback-sites
                     (forbidden
                       (assert (null (funcall checker b b c b b c c b)))))))
    (assert (member 'sb-pcl::call-no-applicable-method
                    (fallback-sites
                     (forbidden
                       (let ((result (funcall checker b b c b c c c c)))
                         (assert (equal (compute-applicable-methods #'site-four (list b b c b))
                                        (car result)))
                         (assert (equal (compute-applicable-methods #'site-four (list c c c c))
                                        (cdr result))))))))))

;;;; Precomputation

(with-test (:name (:precompute-clos :forbidden))
  (assert-error (forbidden (sb-ext:precompute-clos (model-classes *precomputed*)))))

(with-test (:name (:precompute-clos :zero-fallbacks))
  (multiple-value-bind (gfs constructors)
      (sb-ext:precompute-clos (model-classes *precomputed*))
    (assert (plusp gfs))
    (assert (plusp constructors)))
  (let ((before (code-allocations)))
    (multiple-value-bind (gfs constructors)
        (sb-ext:precompute-clos (model-classes *precomputed*))
      (assert (zerop gfs))
      (assert (zerop constructors)))
    (assert (= before (code-allocations))))
  ;; Constant-class MAKE-INSTANCE and the generic functions on the
  ;; model's classes: CONSTRUCT and COMBINATIONS without their error
  ;; cases, which take other paths.
  (let ((items nil))
    (assert (zerop (fallbacks
                     (forbidden
                       (setf items (funcall (model-function *precomputed* "MAKE-ALL")))
                       (dolist (name '("SHOW" "WEIGHT" "KINDS" "VALID-P" "TOUCH"))
                         (mapcar (model-function *precomputed* name) items))))))
    (flet ((data (package instances)
             (mapcar (model-function package "INSTANCE-DATA") instances)))
      (assert (same-result-p (data *compiled* (funcall (model-function *compiled* "MAKE-ALL")))
                             (data *precomputed* items))))))
