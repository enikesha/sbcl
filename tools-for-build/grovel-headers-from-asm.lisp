;;;; Render the Lisp declarations recorded by the ARM64 SDK header probe.
;;;;
;;;;   $SBCL_XC_HOST --script grovel-headers-from-asm.lisp grovel-headers.s OUTPUT
;;;;
;;;; In a cross build, grovel-headers.c compiled with SBCL_CROSS_GROVEL
;;;; leaves one "; SBCL-GROVEL" comment per declaration in the target
;;;; compiler's assembly output, with constant expressions rendered as
;;;; immediates, so no target program runs. The records are:
;;;;
;;;;   text STRING...                  STRING... verbatim
;;;;   type SIGNED WIDTH TEMPLATE...   TEMPLATE with its two {} replaced
;;;;                                   by "signed" or "unsigned" and WIDTH
;;;;   signed NUMBER "NAME"            (defconstant NAME NUMBER)
;;;;   unsigned NUMBER "NAME"          the same, NUMBER modulo 2^64, with
;;;;                                   its hexadecimal value in a comment
;;;;
;;;; STRING..., TEMPLATE... and "NAME" are C string literals, as the C
;;;; preprocessor stringified them; adjacent literals are concatenated.
;;;; The declarations are written to OUTPUT, not to standard output,
;;;; because the cross-compilation host's options may come before --script,
;;;; which then doesn't suppress the banner.

(defun grovel-fail (control &rest arguments)
  (format *error-output* "~?~%" control arguments)
  (sb-ext:exit :code 1 :abort t))

(defun read-c-strings (text start)
  "The concatenation of the C string literals in TEXT from START, which
are separated by whitespace and run to its end."
  (let ((result (make-string-output-stream))
        (index start)
        (end (length text)))
    (loop
      (loop while (and (< index end) (member (char text index) '(#\Space #\Tab)))
            do (incf index))
      (when (= index end)
        (return (get-output-stream-string result)))
      (unless (char= (char text index) #\")
        (grovel-fail "Expected a C string literal at ~S" (subseq text index)))
      (incf index)
      (loop
        (when (>= index end)
          (grovel-fail "Unterminated C string literal in ~S" text))
        (let ((char (char text index)))
          (incf index)
          (cond ((char= char #\") (return))
                ((char/= char #\\) (write-char char result))
                ((>= index end) (grovel-fail "Unterminated escape in ~S" text))
                (t (let ((escaped (char text index)))
                     (incf index)
                     (write-char (case escaped
                                   (#\n #\Newline)
                                   (#\t #\Tab)
                                   ((#\" #\\ #\') escaped)
                                   (t (grovel-fail "Unsupported escape \\~A in ~S" escaped text)))
                                 result)))))))))

(defun split-word (text start)
  "The word of TEXT at START, after any spaces, and the position after it."
  (let* ((begin (or (position-if-not (lambda (char) (member char '(#\Space #\Tab))) text :start start)
                    (length text)))
         (end (or (position-if (lambda (char) (member char '(#\Space #\Tab))) text :start begin)
                  (length text))))
    (values (subseq text begin end) end)))

(defun parse-number (word)
  (or (ignore-errors (parse-integer word))
      (grovel-fail "Expected an integer, not ~S" word)))

(defun fill-template (template &rest values)
  "TEMPLATE with each {} replaced by the next of VALUES."
  (with-output-to-string (stream)
    (loop with index = 0
          for brace = (search "{}" template :start2 index)
          do (write-string template stream :start index :end brace)
             (unless brace (return))
             (when (null values)
               (grovel-fail "Too few values for the template ~S" template))
             (princ (pop values) stream)
             (setf index (+ brace 2)))))

(defun render (record)
  "The Lisp text of one record."
  (multiple-value-bind (kind end) (split-word record 0)
    (cond ((string= kind "text") (read-c-strings record end))
          ((string= kind "type")
           (multiple-value-bind (signed end) (split-word record end)
             (multiple-value-bind (width end) (split-word record end)
               (fill-template (read-c-strings record end)
                              (if (zerop (parse-number signed)) "unsigned" "signed")
                              (parse-number width)))))
          ((member kind '("signed" "unsigned") :test #'string=)
           (multiple-value-bind (number end) (split-word record end)
             (let ((number (parse-number number))
                   (name (read-c-strings record end)))
               (if (string= kind "signed")
                   (format nil "(defconstant ~A ~D)~%" name number)
                   (let ((number (mod number (expt 2 64))))
                     (format nil "(defconstant ~A ~D) ; #x~(~X~)~%" name number number))))))
          (t (grovel-fail "Unknown header probe record: ~A" record)))))

(destructuring-bind (input output) (rest sb-ext:*posix-argv*)
  (let ((prefix "; SBCL-GROVEL ")
        (declarations '()))
    (with-open-file (stream input :external-format :utf-8)
      (loop for line = (read-line stream nil)
            while line
            do (let ((line (string-trim '(#\Space #\Tab #\Return) line)))
                 (when (and (> (length line) (length prefix))
                            (string= prefix line :end2 (length prefix)))
                   (push (render (subseq line (length prefix))) declarations)))))
    (unless declarations
      (grovel-fail "The target compiler emitted no SDK header declarations."))
    (with-open-file (stream output :direction :output :if-exists :supersede
                                   :external-format :utf-8)
      (dolist (declaration (nreverse declarations))
        (write-string declaration stream)))))
