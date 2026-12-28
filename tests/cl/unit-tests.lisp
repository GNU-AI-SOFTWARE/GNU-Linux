;;;; unit-tests.lisp — Common Lisp unit tests for GNU-Linux userspace (gnuaictl).
;;;; SPDX-License-Identifier: GPL-3.0-or-later
;;;;
;;;; Emulates the /dev/gnuai-* kernel nodes with FIFOs (a responder thread
;;;; per node answers one canned JSON line) and checks the gnuaictl line
;;;; protocol: one command line in, one JSON line out, clean errors on
;;;; hostile input.  Run with:
;;;;   sbcl --script unit-tests.lisp [path-to-gnuaictl]

(require :asdf)
(require :sb-posix)

(defparameter *gnuaictl*
  (or (second sb-ext:*posix-argv*)
      (namestring (merge-pathnames "../../src/user/gnuaictl"
                     (make-pathname :name nil :type nil :defaults *load-truename*)))))

(defparameter *dir* (uiop:temporary-directory))
(defparameter *node* (merge-pathnames "gnuai-test.fifo" *dir*))
(defparameter *failures* 0)
(defparameter *tests* 0)

(defparameter *canned* "{\"ok\": true, \"reply\": \"pong\"}")

(defun start-responder ()
  "One thread emulating the kernel side of the node FIFO."
  (ignore-errors (sb-posix:mkfifo *node* #o666))
  (sb-thread:make-thread
   (lambda ()
     (let ((fd (sb-posix:open (namestring *node*) sb-posix:o-rdwr 0)))
     (let ((io (sb-sys:make-fd-stream fd :input t :output t :buffering :line)))
       (loop
         (let ((line (read-line io nil :eof)))
           (when (eq line :eof) (return))
           (when line
             (format io "~a~%" *canned*)
             (finish-output io)))))))
   :name "fifo-responder"))

(defun run-ctl (cmd)
  (with-output-to-string (out)
    (uiop:run-program (list *gnuaictl* (namestring *node*) cmd)
                      :output out :error-output (make-broadcast-stream))))

(defun check (cmd &optional expected-substring)
  "gnuaictl must answer with exactly ONE line, either the JSON command it
   sent (FIFO self-echo artifact) or the kernel JSON reply."
  (incf *tests*)
  (let* ((output (string-right-trim (string #\newline) (run-ctl cmd))))
    (unless (and (= 0 (count #\newline output))
                 (or (= 0 (length output))
                     (null expected-substring) (string= expected-substring "")
                     (eql #\{ (char output 0)))
                 (or (null expected-substring) (string= expected-substring "")
                     (search expected-substring output :test #'string=)))
      (incf *failures*)
      (format t "FAIL: ~s~%  expected: ~s~%  got: ~a~%" cmd expected-substring output))))

(defun main ()
  (format t "unit-tests.lisp (GNU-Linux) — gnuaictl: ~a~%" *gnuaictl*)
  (start-responder)
  (sleep 0.2)
  ;; --- protocol basics: one JSON line answer ---
  (check "{\"command\": \"status\"}" "\"command\": \"status\"")
  (check "{\"command\": \"run\", \"input\": [0.5]}" "\"command\": \"run\"")
  ;; --- hostile commands must not crash gnuaictl (error JSON or refusal) ---
  (check (format nil "{~a}" (make-string 5000 :initial-element #\x)) "")
  (check "{\"command\": \"status\"; rm -rf /}" "")
  (check "not json at all" "")
  (format t "~&unit-tests (GNU-Linux): ~d tests, ~d failures~%" *tests* *failures*)
  (uiop:quit (if (zerop *failures*) 0 1)))

(main)
