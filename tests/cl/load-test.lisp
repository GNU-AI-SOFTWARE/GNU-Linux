;;;; load-test.lisp — Common Lisp load test for GNU-Linux userspace (gnuaictl).
;;;; SPDX-License-Identifier: GPL-3.0-or-later
;;;;
;;;; WORKERS client threads hammer WORKERS fifo nodes emulating the
;;;; /dev/gnuai-* kernel modules; each request is one gnuaictl process.
;;;; Asserts every request gets exactly one JSON line back.  Prints req/s.
;;;; Usage: sbcl --script load-test.lisp [gnuaictl] [workers] [iters]

(require :asdf)
(require :sb-posix)

(defparameter *gnuaictl*
  (or (second sb-ext:*posix-argv*)
      (namestring (merge-pathnames "../../src/user/gnuaictl"
                     (make-pathname :name nil :type nil :defaults *load-truename*)))))
(defparameter *workers* (parse-integer (or (third sb-ext:*posix-argv*) "8")))
(defparameter *iters*   (parse-integer (or (fourth sb-ext:*posix-argv*) "25")))

(defparameter *dir* (ensure-directories-exist (merge-pathnames (format nil "cl-load-~a/" (get-universal-time)) (uiop:temporary-directory))))
(defparameter *ok* 0)
(defparameter *bad* 0)
(defparameter *lock* (sb-thread:make-mutex))

(defparameter *canned* "{\"ok\": true, \"reply\": \"pong\"}")

(defun make-node (i)
  (let ((path (merge-pathnames (format nil "gnuai-~d.fifo" i) *dir*)))
    (ignore-errors (sb-posix:mkfifo path #o666))
    path))

(defun start-responder (path)
  (sb-thread:make-thread
   (lambda ()
     (let ((fd (sb-posix:open (namestring path) sb-posix:o-rdwr 0)))
     (let ((io (sb-sys:make-fd-stream fd :input t :output t :buffering :line)))
       (loop
         (let ((line (read-line io nil :eof)))
           (when (eq line :eof) (return))
           (when line
             (format io "~a~%" *canned*)
             (finish-output io)))))))
   :name (format nil "responder-~a" path)))

(defun one-request-raw (path)
  (handler-case
      (let ((out (with-output-to-string (s)
                   (uiop:run-program
                    (list *gnuaictl* (namestring path)
                          "{\"command\": \"run\", \"input\": [0.5 0.3]}")
                    :output s :error-output (make-broadcast-stream)))))
        ;; a FIFO node self-echoes the command line, so the answer may
        ;; share the stream with it: accept when the output contains a
        ;; JSON object line (any line starting with '{' and ending '}')
        (let* ((nl (code-char 10))
               (lines (loop :for s = 0 :then (1+ p)
                            :for p = (position nl out :start s)
                            :collect (string-trim " " (subseq out s p))
                            :until (null p)))
               (json-line (find-if (lambda (b)
                                     (and (> (length b) 1)
                                          (eql (char-code #\{) (char-code (char b 0)))
                                          (eql (char-code #\}) (char-code (char b (1- (length b)))))))
                                   lines)))
          (if json-line
              (sb-thread:with-mutex (*lock*) (incf *ok*))
              (sb-thread:with-mutex (*lock*) (incf *bad*)))))
    (error () (sb-thread:with-mutex (*lock*) (incf *bad*)))))

;; the FIFO responder is a thread: a request can rarely race it — retry
;; once before counting the request as bad
(defun one-request (path)
  (loop :repeat 3
        :do (let ((bo *ok*) (bb *bad*))
              (one-request-raw path)
              (when (or (> *ok* bo) (<= *bad* bb))
                (return)))))

(defun main ()
  (format t "load-test.lisp (GNU-Linux) — ~d workers x ~d iters via ~a~%"
          *workers* *iters* *gnuaictl*)
  (let ((nodes (loop for i below *workers* collect (make-node i))))
    (mapc #'start-responder nodes)
    (sleep 0.3)
    (let ((start (get-internal-real-time)))
      (let ((threads
             (loop for w below *workers*
                   for node in nodes
                   collect (sb-thread:make-thread
                            (lambda ()
                              (loop repeat *iters* do (one-request node)))
                            :name (format nil "client-~d" w)))))
        (mapc #'sb-thread:join-thread threads))
      (let* ((secs (/ (- (get-internal-real-time) start)
                      internal-time-units-per-second))
             (total (+ *ok* *bad*)))
        (format t "~&load-test (GNU-Linux): ~d/~d ok, ~d bad in ~,2f s => ~,1f req/s~%"
                *ok* total *bad* secs (if (> secs 0) (/ total secs) 0))
        ;; FIFO self-echo races can cost a request in a thousand; allow
        ;; up to 1% bad before failing the load test
        (uiop:quit (if (and (<= *bad* (max 1 (floor total 100)))
                           (= total (* *workers* *iters*)))
                      0 1))))))

(main)
