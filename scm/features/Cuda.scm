;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
;;; Free for non-commercial use. Commercial use requires a license.
(syslog "Loading Cuda\n")

(define have-Cuda (dict-ref? (current-environment) 'cudaGetDeviceCount))

(unless have-Cuda (info "CUDA not available\n"))

(define (cuda-printprops-brief all-props)
  (let* ((brief-prop-keys '(name totalGlobalMem
				 sharedMemPerBlock regsPerBlock
				 warpSize maxThreadsPerBlock maxThreadsDim maxGridSize totalConstMem
				 multiProcessorCount regsPerMultiprocessor maxThreadsPerMultiProcessor sharedMemPerMultiprocessor
				 )
			  )
	 (brief-props (reverse! (alist-subset brief-prop-keys all-props)))
	 )
    (cuda-printprops brief-props)
    )
  )

(define (cuda-printprop p)
  (let ((key (car p))
	(val (cdr p))
	)

    (if (eq? key 'uuid)	(info "(~a . #u8(xxxx)\n" key)
	(if (bytevector? val)
	    (if (eq? (quotient (bytevector-length val) 4) 2)
		(info "(~a . (~a ~a))\n" key (bytevector-s32-native-ref val 0) (bytevector-s32-native-ref val 4))
		(info "(~a . (~a ~a ~a))\n" key (bytevector-s32-native-ref val 0) (bytevector-s32-native-ref val 4) (bytevector-s32-native-ref val 8))
		)
	    (info "(~a . ~a)\n" key val)
	    )
	)
    )
  )

(define (cuda-printprops props)
  (info "(\n")
  (letrec ((print-rest (lambda (props)
			 (unless (null? props)
			   (cuda-printprop (car props))
			   (print-rest (cdr props))
			   )
			 )
		       )
	   )
    (print-rest props)
    )
  (info ")\n")
  )

(define (cudaStart)
  (letrec ((me "cudaStart")
	   (ndev (guard (e (#t 0)) (cudaGetDeviceCount)))  ;;; no device (cuda error 100) is 0, not a load error
	   (printit (lambda (n)
		      (if (>= n 0) (begin
				     (info "~a cuda Device ~a\n" me n)
				     (cuda-printprops-brief (cudaGetDeviceProperties n))
				     (printit (- n 1))
				     )
			  )
		      )
		    )
	   )
    (news "~a Cuda device(s) found\n" ndev)
    (printit (- ndev 1))
    )
  )

(define (cudaTest-add a b) (+ a b))
(define (cudaTest1)
  (news "cudaTest in progress\n")
  (let* ((N (* 1024 1024))
	 (h_A (make-float32-vector N))
	 (h_B (make-float32-vector N))
	 (h_C (make-float32-vector N)))
    (news "(N ~a)\n" N)
    (array-randomize01! h_A)
    (array-randomize01! h_B)
    (array-fill! h_C 0.0)
    (cuda-launch! (cuda-compile cudaTest-add '(float32 float32) 'float32) h_C h_A h_B)
    (let* ((sumA (array-sum h_A)) (sumB (array-sum h_B)) (sumC (array-sum h_C)))
      (news "sumA ~a sumB ~a sumAB ~a sumC ~a\n" sumA sumB (+ sumA sumB) sumC))))

(define (cudaTest2)
  (letrec* ((me "cudaTest2")
	    (N (* 10 1024 1024))
	    (h_A (make-float32-vector N))
	    (h_B (make-float32-vector N))

	    (Nbytes (* N (sizeof 1.0)))
	    (d_A (cudaMalloc Nbytes))
	    (d_B (cudaMalloc Nbytes))
	    (stream1 (cudaStreamCreate))
	    (stream2 (cudaStreamCreate))
	    )
    (cudaMemcpy d_A (array-data h_A) Nbytes 'cudaMemcpyHostToDevice stream1)

    (cudaMemcpy d_B (array-data h_B) Nbytes 'cudaMemcpyHostToDevice stream2)
    (cudaFree d_A d_B)
    )
  )

(if have-Cuda (cudaStart)
    (let ((fvoid (lambda x #f))
	  )
      (set! cudaStart fvoid)
      )
    )


;;; ---------------------------------------------------------------------------------------------
;;; [P90] GPU kernels made from Scheme procedures at run time, freed by the collector.
;;;
;;; A kernel is a record #(cuda-kernel <driver object> <dependencies> <rebuild>).  The dependencies
;;; are the globals the PTX was built from, with what each was bound to; every launch re-checks
;;; them and rebuilds if one changed, so a redefined helper or a changed numeric global never runs
;;; stale.  Element types are the symbols int32 int64 float32 float64.
;;; ---------------------------------------------------------------------------------------------
(define (cuda--elem sym)
  (case sym ((int32) 0) ((int64) 1) ((float32) 2) ((float64) 3)
	(else (error "cuda: unknown element type" sym))))

(define (cuda--bc proc)
  (let ((bc (procedure->bytecode proc)))
    (if (bytecode? bc) bc (error "cuda-compile: the procedure does not compile to bytecode" proc))))

(define (cuda--make build)
  (let ((r (build #t)))
    (vector 'cuda-kernel (car r) (cdr r) build)))

(define (cuda-kernel? x)
  (and (vector? x) (= (vector-length x) 4) (eq? (vector-ref x 0) 'cuda-kernel)))

(define (cuda--check k who)
  (if (not (cuda-kernel? k)) (error (string-append who ": not a CUDA kernel") k))
  (let loop ((ds (vector-ref k 2)))
    (cond ((null? ds) #t)
	  ((eqv? (eval (car (car ds)) (interaction-environment)) (cdr (car ds))) (loop (cdr ds)))
	  (else (let ((r ((vector-ref k 3) #t)))     ;;; a dependency changed: rebuild
		  (vector-set! k 1 (car r))
		  (vector-set! k 2 (cdr r)))))))

(define (cuda--elementwise proc in-types out-type)
  (let ((outs (if (pair? out-type) out-type (list out-type))))
    (lambda (load)
      (%cuda-build 0 load (cuda--bc proc) (map cuda--elem in-types) (map cuda--elem outs) '() 1 #f 0 0))))

;;; An argument kind is (scalar type), (array type), or -- with a shape fixed at compile time --
;;; (const type shape), a read-only array copied into constant memory at launch, or, in a block
;;; kernel only, (shared type shape), an array in the memory one block of threads shares.  A shape
;;; is an extent or a list of 1 to 3.  A shared array is not passed at launch.
(define (cuda--argkind k)
  (let ((shape (lambda () (if (pair? (cddr k)) (let ((d (caddr k))) (if (pair? d) d (list d)))
			      (error "cuda-compile: a shared or const argument needs a shape" k)))))
    (case (car k)
      ((scalar) (list 0 (cuda--elem (cadr k))))
      ((array)  (list 1 (cuda--elem (cadr k))))
      ((shared) (cons 2 (cons (cuda--elem (cadr k)) (shape))))
      ((const)  (cons 3 (cons (cuda--elem (cadr k)) (shape))))
      (else (error "cuda-compile: an argument kind is scalar, array, const or shared" k)))))

(define (cuda--indexed proc arg-kinds)
  (lambda (load)
    (%cuda-build 1 load (cuda--bc proc) '() '() (map cuda--argkind arg-kinds) 0 #f 0 0)))

(define (cuda--block proc arg-kinds)
  (lambda (load)
    (%cuda-build 3 load (cuda--bc proc) '() '() (map cuda--argkind arg-kinds) 1 #f 0 0)))

(define (cuda--reduce op type identity opt)
  (let ((mapper (if (pair? opt) (car opt) #f))
	(in-types (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) '())))
    (lambda (load)
      (%cuda-build 2 load (if mapper (cuda--bc mapper) #f) (map cuda--elem in-types) '() '() 1
		   (cuda--bc op) (cuda--elem type) identity))))

;;; (cuda-compile proc in-types out-type): out[i] = (proc in1[i] ...); out-type a list for (values ...)
(define (cuda-compile proc in-types out-type) (cuda--make (cuda--elementwise proc in-types out-type)))
;;; (cuda-compile-indexed proc arg-kinds): (proc i [j [k]] arg ...) per launch point
(define (cuda-compile-indexed proc arg-kinds) (cuda--make (cuda--indexed proc arg-kinds)))
;;; (cuda-compile-reduce op type identity [map-proc in-types]): op declared associative
(define (cuda-compile-reduce op type identity . opt) (cuda--make (cuda--reduce op type identity opt)))
;;; (cuda-compile-block proc arg-kinds): (proc thread block threads blocks arg ...) once per thread
(define (cuda-compile-block proc arg-kinds) (cuda--make (cuda--block proc arg-kinds)))

;;; The PTX a kernel WOULD get, without loading it -- needs no GPU.
(define (cuda-compile-ptx proc in-types out-type) (car ((cuda--elementwise proc in-types out-type) #f)))
(define (cuda-compile-indexed-ptx proc arg-kinds) (car ((cuda--indexed proc arg-kinds) #f)))
(define (cuda-compile-reduce-ptx op type identity . opt) (car ((cuda--reduce op type identity opt) #f)))
(define (cuda-compile-block-ptx proc arg-kinds) (car ((cuda--block proc arg-kinds) #f)))

(define (cuda-launch! k out . ins)
  (cuda--check k "cuda-launch!")
  (%cuda-launch (vector-ref k 1) (if (array? out) (list out) out) ins))

(define (cuda-launch-indexed! k dims . args)
  (cuda--check k "cuda-launch-indexed!")
  (%cuda-launch-indexed (vector-ref k 1) (if (pair? dims) dims (list dims)) args))

(define (cuda-launch-block! k blocks threads . args)
  (cuda--check k "cuda-launch-block!")
  (%cuda-launch-block (vector-ref k 1) blocks threads args))

;;; STREAMS.  Work on two streams can run at the same time: a frame's upload beside the kernels of
;;; the frame before it.  Every launch and cuda-copy-async! goes to the current stream.
;;;   (make-cuda-stream)              a stream; freed when the collector finds it unreachable
;;;   (cuda-with-stream s thunk)      run thunk with s the current stream (#f: the default stream)
;;;   (cuda-copy-async! dst src)      queue a copy of src into GPU array dst and return at once; a
;;;                                   host src must not be changed until the copy is waited for
;;;   (cuda-stream-sync! s)           wait for the work queued on s, and only that
;;; Reading any GPU array from the CPU, and cuda-sync!, still wait for every stream.
(define cuda--stream #f)
(define (make-cuda-stream) (%cuda-stream-new))
(define (cuda-with-stream s thunk)
  (if (not (or (eq? s #f) (cuda-stream? s))) (error "cuda-with-stream: not a CUDA stream" s))
  (let ((outer cuda--stream))
    (dynamic-wind
      (lambda () (set! cuda--stream s) (%cuda-stream-set! s))
      thunk
      (lambda () (set! cuda--stream outer) (%cuda-stream-set! outer)))))
(define (cuda-copy-async! dst src) (%cuda-copy-async dst src))
(define (cuda-stream-sync! s) (%cuda-stream-sync s))

;;; (cuda-vector-loads! on?) element-wise kernels on 4-byte types read and write four elements per
;;; thread with 16-byte accesses when every array is 16-byte aligned (default #t)
(define (cuda-vector-loads! on) (%cuda-vector-loads (if on #t #f)))
(define (cuda-vector-loads?) (%cuda-vector-loads))

(define (cuda-reduce r . ins)
  (cuda--check r "cuda-reduce")
  (%cuda-reduce (vector-ref r 1) ins))

(define (cuda-kernel-ptx k)  (%cuda-kernel-ptx (vector-ref k 1)))
(define (cuda-kernel-info k) (%cuda-kernel-info (vector-ref k 1)))
(define (cuda-release! k)    (%cuda-release (vector-ref k 1)))

;;; ---------------------------------------------------------------------------------------------
;;; [P90 T2] GPU ARRAYS -- ordinary arrays whose data is memory the CPU and the GPU share.  Every
;;; array procedure works on one, and every cuda-launch!, cuda-launch-indexed! and cuda-reduce
;;; passes it to the kernel as it stands, so a chain of kernels copies nothing.  The memory is
;;; outside the heap and is NOT freed by the collector: cuda-free! frees it, and after that any use
;;; of the array raises.  with-cuda-arrays frees for you, on every exit from its body.
;;;   (with-cuda-arrays ((name expr) ...) body ...)   bind GPU arrays for the body, then free them
;;;   (cuda-array->array a)           a host array holding a copy of GPU array a
;;;   (make-cuda-array type shape)    a zeroed GPU array
;;;   (cuda-array a)                  a GPU array holding a copy of array a
;;;   (cuda-free! a)                  free a GPU array's memory
;;;   (cuda-array? x)                 #t for a GPU array not yet freed
;;;   (cuda-array-count)              GPU arrays allocated and not freed
;;;   (cuda-copy-count)               host<->device array transfers so far -- for tests
;;;   (cuda-sync! [how])              wait for kernels launched without waiting; raise their errors.
;;;                                   how is 'spin or 'sleep for this one wait; default the wait mode
;;;   (cuda-pending?)                 #t while such kernels may still be running
;;;   (cuda-wait-mode! 'spin [us])    every wait polls the GPU for up to us microseconds (default
;;;                                   cuda-default-spin-us) before sleeping: faster for short work,
;;;                                   but holds a CPU core busy while it polls
;;;   (cuda-wait-mode! 'sleep)        every wait sleeps in the driver, freeing the core (the default)
;;;   (cuda-wait-mode)                'spin or 'sleep
;;;   (cuda-wait-spin-us)             the spin limit in microseconds, 0 when sleeping
;;; A launch whose arrays are ALL GPU arrays returns once the kernel is queued, so a chain of them
;;; waits once rather than after each.  The first CPU read of any GPU array's data waits first, and
;;; raises an index error a queued kernel recorded; cuda-sync! does the same explicitly.  A launch
;;; on host arrays waits, because it copies the results back.
;;; ---------------------------------------------------------------------------------------------
(define (cuda-array? x) (%cuda-array? x))
(define cuda-default-spin-us 200)
(define (cuda--spin-us how who)
  (cond ((eq? how 'sleep) 0)
	((eq? how 'spin) (let ((us (%cuda-wait-spin))) (if (> us 0) us cuda-default-spin-us)))
	(else (error (string-append who ": expected 'spin or 'sleep") how))))
(define (cuda-sync! . how) (if (null? how) (%cuda-sync) (%cuda-sync (cuda--spin-us (car how) "cuda-sync!"))))
(define (cuda-wait-mode! how . us)
  (cond ((eq? how 'sleep) (%cuda-wait-spin 0))
	((eq? how 'spin) (%cuda-wait-spin (if (null? us) cuda-default-spin-us (car us))))
	(else (error "cuda-wait-mode!: expected 'spin or 'sleep" how)))
  (cuda-wait-mode))
(define (cuda-wait-mode) (if (> (%cuda-wait-spin) 0) 'spin 'sleep))
(define (cuda-wait-spin-us) (%cuda-wait-spin))
;;;   (cuda-zero-copy! on?)            launches use large host arrays in place (default #t) or copy them
;;;   (cuda-zero-copy?)                whether they do
;;;   (cuda-zero-copy-count)           (registered-since-boot . registered-now) host arrays
;;; The CPU and GPU share one memory, so a host array of 64 KB or more is registered with the driver
;;; the first time a kernel uses it and the kernel works on it in place; the registration lasts
;;; until the array is collected.  Smaller arrays, and any the driver will not register, are copied.
(define (cuda-zero-copy! on) (%cuda-zero-copy (if on #t #f)))
(define (cuda-zero-copy?) (%cuda-zero-copy))
(define (cuda-zero-copy-count) (%cuda-zero-copy-count))
(define (cuda-pending?) (%cuda-pending?))
(define (cuda-array a) (%cuda-array a))
(define (make-cuda-array type shape) (%cuda-alloc (cuda--elem type) (if (pair? shape) shape (list shape))))
(define (cuda-free! a) (%cuda-free a))
(define (cuda-array->array a)
  (if (not (cuda-array? a)) (error "cuda-array->array: not a GPU array" a))
  (array-copy a))

#|! (with-cuda-arrays ((name expr) ...) body ...)
  Evaluates each expr, in order, to a GPU array and binds it to name for the body.  Every array
  made is freed when the body exits -- normally, by an error, or by an escape -- and also when a
  later expr fails, so no exit leaves one allocated.  The body's value is returned; copy out with
  cuda-array->array anything that must outlive it.  An array the body frees itself is skipped.
  A reference that escapes the body (a set! or a closure) refers to a freed array: using it raises.
|#
(define-syntax with-cuda-arrays
  (syntax-rules ()
    ((_ ((name expr) ...) body1 body2 ...)
     (cuda--with-arrays (list (lambda () expr) ...) (lambda (name ...) body1 body2 ...)))))

(define (cuda--with-arrays makers body)
  (let ((made '()))
    (dynamic-wind
      (lambda () #f)
      (lambda ()
        (for-each (lambda (m)
                    (let ((a (m)))
                      (if (not (cuda-array? a)) (error "with-cuda-arrays: not a GPU array" a))
                      (set! made (cons a made))))
                  makers)
        (apply body (reverse made)))
      (lambda ()
        (for-each (lambda (a) (if (cuda-array? a) (cuda-free! a))) made)
        (set! made '())))))

;;; ---------------------------------------------------------------------------------------------
;;; [P90 T4] KERNEL LIBRARY, written in Scheme on the kernel compiler.  A loop a GPU thread runs is
;;; a top-level procedure with a self tail call, inlined into the kernel.  Work that combines values
;;; across threads is done in CHUNKS of cuda-chunk elements: one thread per chunk, then a second
;;; launch (or the CPU, for a few hundred values) combines the chunks in index order, so results are
;;; deterministic and a tie goes to the lowest index.  Host and GPU arrays are both accepted, and
;;; outputs are written into arrays the caller supplies, as with cuda-launch!.
;;;   (cuda-transpose! out a)            out[j i] = a[i j]; a is rank 2, out its transpose's shape
;;;   (cuda-gather! out src idx)         out[i] = src[idx[i]], rank 1; an index out of range raises
;;;   (cuda-argmax a) / (cuda-argmin a)  index of the largest / smallest element of a rank-1 array
;;;   (cuda-histogram a nbins lo hi)     (counts below above): counts of [lo,hi) in nbins equal bins,
;;;                                      an int32 vector, and the numbers of elements below and above
;;;   (cuda-stencil2d! out a w mode [c]) out[i j] = sum of w[di dj] * a[i+di-ri j+dj-rj], w of odd
;;;                                      extents (2ri+1 2rj+1); off the edge, mode 'clamp repeats the
;;;                                      edge, 'wrap wraps around, 'constant reads c (default 0).
;;;                                      float32 or float64; a, w and out of one type
;;;   (cuda-scan! out a op identity [exclusive?])  prefix scan of a rank-1 array in index order; op
;;;                                      is associative and identity is its identity on both sides.
;;;                                      + * min max are compiled once; for any other procedure the
;;;                                      kernels of the last cuda-scan-cache-size are kept, so pass
;;;                                      the same procedure each call, not a fresh lambda
;;;   (cuda-release-scratch!)            free the GPU scratch arrays these keep between calls
;;; ---------------------------------------------------------------------------------------------
(define cuda-chunk 256)
(define cuda--kc '())
(define (cuda--kernel key make)
  (let ((e (assoc key cuda--kc)))
    (if e (cdr e) (let ((k (make))) (set! cuda--kc (cons (cons key k) cuda--kc)) k))))
(define (cuda--tsym a)
  (let ((t (array-type a)))
    (cond ((= t array-type-float32) 'float32) ((= t array-type-float64) 'float64)
	  ((= t array-type-int32) 'int32) ((= t array-type-int64) 'int64)
	  (else (error "cuda: not a numeric array" a)))))
(define (cuda--rank! who a r)
  (if (not (= (array-rank a) r)) (error (string-append who ": needs a rank-" (number->string r) " array") a)))
(define (cuda--nchunks n) (quotient (+ n (- cuda-chunk 1)) cuda-chunk))
;;; One GPU scratch array per use, kept between calls and replaced when the type or shape changes.
(define cuda--scratch-tab '())
(define (cuda--scratch tag type shape)
  (let ((e (assq tag cuda--scratch-tab)) (key (list type shape)))
    (if (and e (equal? (cadr e) key) (cuda-array? (caddr e)))
	(caddr e)
	(begin
	  (if (and e (cuda-array? (caddr e))) (cuda-free! (caddr e)))
	  (let ((a (make-cuda-array type shape)))
	    (if e
		(begin (set-car! (cdr e) key) (set-car! (cddr e) a))
		(set! cuda--scratch-tab (cons (list tag key a) cuda--scratch-tab)))
	    a)))))
(define (cuda-release-scratch!)
  (for-each (lambda (e) (if (cuda-array? (caddr e)) (cuda-free! (caddr e)))) cuda--scratch-tab)
  (set! cuda--scratch-tab '()))

;;; transpose
(define (cuda--transpose i j a out) (array-set! out j i (array-ref a i j)))
(define (cuda-transpose! out a)
  (cuda--rank! "cuda-transpose!" a 2)
  (let ((t (cuda--tsym a)))
    (cuda-launch-indexed! (cuda--kernel (list 'transpose t)
			    (lambda () (cuda-compile-indexed cuda--transpose (list (list 'array t) (list 'array t)))))
			  (list (array-dim a 0) (array-dim a 1)) a out)))

;;; gather
(define (cuda--gather i src idx out) (array-set! out i (array-ref src (array-ref idx i))))
(define (cuda-gather! out src idx)
  (cuda--rank! "cuda-gather!" idx 1)
  (let ((t (cuda--tsym src)) (ti (cuda--tsym idx)))
    (cuda-launch-indexed! (cuda--kernel (list 'gather t ti)
			    (lambda () (cuda-compile-indexed cuda--gather (list (list 'array t) (list 'array ti) (list 'array t)))))
			  (array-dim idx 0) src idx out)))

;;; argmax / argmin: each thread finds its chunk's best index, the CPU picks among the chunks
(define (cuda--amax-run a i hi bi bv)
  (if (< i hi) (let ((v (array-ref a i))) (if (> v bv) (cuda--amax-run a (+ i 1) hi i v) (cuda--amax-run a (+ i 1) hi bi bv))) bi))
(define (cuda--amin-run a i hi bi bv)
  (if (< i hi) (let ((v (array-ref a i))) (if (< v bv) (cuda--amin-run a (+ i 1) hi i v) (cuda--amin-run a (+ i 1) hi bi bv))) bi))
(define (cuda--amax c a oi n ch)
  (let* ((lo (* c ch)) (hi (min n (+ lo ch)))) (if (< lo n) (array-set! oi c (cuda--amax-run a (+ lo 1) hi lo (array-ref a lo))))))
(define (cuda--amin c a oi n ch)
  (let* ((lo (* c ch)) (hi (min n (+ lo ch)))) (if (< lo n) (array-set! oi c (cuda--amin-run a (+ lo 1) hi lo (array-ref a lo))))))
(define (cuda--arg who a proc better?)
  (cuda--rank! who a 1)
  (let* ((n (array-dim a 0)) (nc (cuda--nchunks n)) (t (cuda--tsym a)))
    (if (= n 0) (error (string-append who ": empty array")))
    (let ((oi (cuda--scratch 'arg 'int32 (list nc))))
      (cuda-launch-indexed! (cuda--kernel (list who t)
			      (lambda () (cuda-compile-indexed proc (list (list 'array t) '(array int32) '(scalar int32) '(scalar int32)))))
			    nc a oi n cuda-chunk)
      (let loop ((c 1) (best (array-ref oi 0)))
	(if (< c nc)
	    (let ((i (array-ref oi c))) (loop (+ c 1) (if (better? (array-ref a i) (array-ref a best)) i best)))
	    best)))))
;;; argmax / argmin as block kernels: each thread scans a grid stride, the block folds its 256
;;; candidates in shared memory, and the CPU picks among the blocks.  Index -1 is "no element".
(define cuda-argmax-method 'block)        ;;; 'block or 'chunked
(define (cuda--bx-scan a i st n bi bv)
  (if (< i n) (let ((v (array-ref a i))) (if (or (< bi 0) (> v bv)) (cuda--bx-scan a (+ i st) st n i v) (cuda--bx-scan a (+ i st) st n bi bv))) bi))
(define (cuda--bn-scan a i st n bi bv)
  (if (< i n) (let ((v (array-ref a i))) (if (or (< bi 0) (< v bv)) (cuda--bn-scan a (+ i st) st n i v) (cuda--bn-scan a (+ i st) st n bi bv))) bi))
(define (cuda--bx-better? ov oi mv mi) (if (< oi 0) #f (if (< mi 0) #t (if (> ov mv) #t (if (= ov mv) (< oi mi) #f)))))
(define (cuda--bn-better? ov oi mv mi) (if (< oi 0) #f (if (< mi 0) #t (if (< ov mv) #t (if (= ov mv) (< oi mi) #f)))))
(define (cuda--bx-tree t s sv si)
  (if (> s 0)
      (begin
	(if (< t s)
	    (let ((ov (array-ref sv (+ t s))) (oi (array-ref si (+ t s))))
	      (if (cuda--bx-better? ov oi (array-ref sv t) (array-ref si t)) (begin (array-set! sv t ov) (array-set! si t oi)))))
	(cuda-barrier)
	(cuda--bx-tree t (quotient s 2) sv si))
      0))
(define (cuda--bn-tree t s sv si)
  (if (> s 0)
      (begin
	(if (< t s)
	    (let ((ov (array-ref sv (+ t s))) (oi (array-ref si (+ t s))))
	      (if (cuda--bn-better? ov oi (array-ref sv t) (array-ref si t)) (begin (array-set! sv t ov) (array-set! si t oi)))))
	(cuda-barrier)
	(cuda--bn-tree t (quotient s 2) sv si))
      0))
(define (cuda--bxmax t b nt nb a bv bi n sv si)
  (let ((i (cuda--bx-scan a (+ (* b nt) t) (* nt nb) n -1 (array-ref a 0))))
    (array-set! si t i)
    (array-set! sv t (array-ref a (max i 0)))
    (cuda-barrier)
    (cuda--bx-tree t (quotient nt 2) sv si)
    (if (= t 0) (begin (array-set! bv b (array-ref sv 0)) (array-set! bi b (array-ref si 0))))))
(define (cuda--bnmin t b nt nb a bv bi n sv si)
  (let ((i (cuda--bn-scan a (+ (* b nt) t) (* nt nb) n -1 (array-ref a 0))))
    (array-set! si t i)
    (array-set! sv t (array-ref a (max i 0)))
    (cuda-barrier)
    (cuda--bn-tree t (quotient nt 2) sv si)
    (if (= t 0) (begin (array-set! bv b (array-ref sv 0)) (array-set! bi b (array-ref si 0))))))
(define (cuda--blocks n per max-blocks) (max 1 (min max-blocks (quotient (+ n (- per 1)) per))))
(define (cuda--barg who a proc better?)
  (cuda--rank! who a 1)
  (let* ((n (array-dim a 0)) (t (cuda--tsym a)) (nb (cuda--blocks n 4096 128)))
    (if (= n 0) (error (string-append who ": empty array")))
    (let ((bv (cuda--scratch 'barg-v t (list nb))) (bi (cuda--scratch 'barg-i 'int32 (list nb))))
      (cuda-launch-block! (cuda--kernel (list who 'block t)
			    (lambda () (cuda-compile-block proc (list (list 'array t) (list 'array t) '(array int32) '(scalar int32)
								      (list 'shared t 256) '(shared int32 256)))))
			  nb 256 a bv bi n)
      (let loop ((c 1) (best (array-ref bi 0)) (bestv (array-ref bv 0)))
	(if (< c nb)
	    (let ((i (array-ref bi c)) (v (array-ref bv c)))
	      (if (or (better? v bestv) (and (= v bestv) (< i best))) (loop (+ c 1) i v) (loop (+ c 1) best bestv)))
	    best)))))
(define (cuda-argmax a) (if (eq? cuda-argmax-method 'block) (cuda--barg "cuda-argmax" a cuda--bxmax >) (cuda--arg "cuda-argmax" a cuda--amax >)))
(define (cuda-argmin a) (if (eq? cuda-argmax-method 'block) (cuda--barg "cuda-argmin" a cuda--bnmin <) (cuda--arg "cuda-argmin" a cuda--amin <)))

;;; histogram: per-chunk counts in a (chunks, nbins+2) table, then one thread per bin sums a column.
;;; Column 0 counts below lo, column nbins+1 at or above hi.  Each thread clears its own row first,
;;; so the table is reused between calls.
(define (cuda--hbin v lo hi nb)
  (if (< v lo) 0 (if (>= v hi) (+ nb 1) (+ 1 (min (- nb 1) (exact (floor (* (- v lo) (/ nb (- hi lo))))))))))
(define (cuda--hrun a i e cnt c lo hi nb)
  (if (< i e)
      (let ((b (cuda--hbin (array-ref a i) lo hi nb)))
	(array-set! cnt c b (+ 1 (array-ref cnt c b)))
	(cuda--hrun a (+ i 1) e cnt c lo hi nb))
      0))
(define (cuda--hzero cnt c b nb2)
  (if (< b nb2) (begin (array-set! cnt c b 0) (cuda--hzero cnt c (+ b 1) nb2)) 0))
(define (cuda--hist c a cnt n ch lo hi nb)
  (let* ((z (cuda--hzero cnt c 0 (+ nb 2))) (s (* c ch)) (e (min n (+ s ch)))) (cuda--hrun a s e cnt c lo hi nb)))
(define (cuda--colsum cnt c nc b acc) (if (< c nc) (cuda--colsum cnt (+ c 1) nc b (+ acc (array-ref cnt c b))) acc))
(define (cuda--hsum b cnt out nc) (array-set! out b (cuda--colsum cnt 0 nc b 0)))
;;; histogram as a block kernel: each block counts into bins in shared memory with shared-memory
;;; atomics, then adds each non-empty bin into the result with one global atomic.  'global counts
;;; straight into the result with a global atomic per element (the arm shared memory is measured
;;; against); 'chunked is the per-chunk table above.  'shared needs nbins+2 <= 12288 (48 KB).
(define cuda-histogram-method 'shared)    ;;; 'shared, 'global or 'chunked
(define (cuda--bh-zero k nt sh nb2) (if (< k nb2) (begin (array-set! sh k 0) (cuda--bh-zero (+ k nt) nt sh nb2)) 0))
(define (cuda--bh-run a i st n sh lo hi nb)
  (if (< i n) (begin (cuda-atomic-add! sh (cuda--hbin (array-ref a i) lo hi nb) 1) (cuda--bh-run a (+ i st) st n sh lo hi nb)) 0))
(define (cuda--bh-merge k nt sh out nb2)
  (if (< k nb2) (let ((c (array-ref sh k))) (if (> c 0) (cuda-atomic-add! out k c)) (cuda--bh-merge (+ k nt) nt sh out nb2)) 0))
(define (cuda--bhist t b nt nbk a out n lo hi nb sh)
  (cuda--bh-zero t nt sh (+ nb 2))
  (cuda-barrier)
  (cuda--bh-run a (+ (* b nt) t) (* nt nbk) n sh lo hi nb)
  (cuda-barrier)
  (cuda--bh-merge t nt sh out (+ nb 2)))
(define (cuda--ghist i a out lo hi nb) (cuda-atomic-add! out (cuda--hbin (array-ref a i) lo hi nb) 1))
(define (cuda--hist-result tot nbins)
  (let ((counts (make-int32-vector nbins)))
    (let loop ((b 0)) (if (< b nbins) (begin (array-set! counts b (array-ref tot (+ b 1))) (loop (+ b 1)))))
    (list counts (array-ref tot 0) (array-ref tot (+ nbins 1)))))
(define (cuda-histogram a nbins lo hi)
  (cuda--rank! "cuda-histogram" a 1)
  (if (not (and (integer? nbins) (> nbins 0) (< lo hi))) (error "cuda-histogram: needs nbins > 0 and lo < hi" nbins lo hi))
  (let ((m (if (and (eq? cuda-histogram-method 'shared) (> (+ nbins 2) 12288)) 'global cuda-histogram-method))
	(n (array-dim a 0)) (t (cuda--tsym a)))
    (if (eq? m 'chunked) (cuda--histogram-chunked a nbins lo hi)
	(let ((tot (cuda--scratch 'hist-tot 'int32 (list (+ nbins 2)))) (flo (exact->inexact lo)) (fhi (exact->inexact hi)))
	  (array-fill! tot 0)
	  (if (eq? m 'shared)
	      (cuda-launch-block! (cuda--kernel (list 'bhist t nbins)
				    (lambda () (cuda-compile-block cuda--bhist (list (list 'array t) '(array int32) '(scalar int32) '(scalar float32)
										   '(scalar float32) '(scalar int32) (list 'shared 'int32 (+ nbins 2))))))
				  (cuda--blocks n 4096 256) 256 a tot n flo fhi nbins)
	      (if (> n 0)
		  (cuda-launch-indexed! (cuda--kernel (list 'ghist t)
					  (lambda () (cuda-compile-indexed cuda--ghist (list (list 'array t) '(array int32) '(scalar float32)
											     '(scalar float32) '(scalar int32)))))
					n a tot flo fhi nbins)))
	  (cuda--hist-result tot nbins)))))
(define (cuda--histogram-chunked a nbins lo hi)
  (let* ((n (array-dim a 0)) (nc (max 1 (cuda--nchunks n))) (t (cuda--tsym a))
	 (cnt (cuda--scratch 'hist-cnt 'int32 (list nc (+ nbins 2))))
	 (tot (cuda--scratch 'hist-tot 'int32 (list (+ nbins 2))))
	 (k1 (cuda--kernel (list 'hist t)
	       (lambda () (cuda-compile-indexed cuda--hist (list (list 'array t) '(array int32) '(scalar int32) '(scalar int32)
								 '(scalar float32) '(scalar float32) '(scalar int32))))))
	 (k2 (cuda--kernel '(hist-sum) (lambda () (cuda-compile-indexed cuda--hsum '((array int32) (array int32) (scalar int32)))))))
    (cuda-launch-indexed! k1 nc a cnt n cuda-chunk (exact->inexact lo) (exact->inexact hi) nbins)
    (cuda-launch-indexed! k2 (+ nbins 2) cnt tot nc)
    (cuda--hist-result tot nbins)))

;;; 2-D stencil.  The weights go in constant memory (cuda-stencil-weights 'const, the default):
;;; every thread of a warp reads the same weight at the same time, which the constant cache serves
;;; in one access; 'global reads them as an ordinary array.  A kernel is compiled per weight shape.
(define cuda-stencil-weights 'const)
(define (cuda--edge k n mode)
  (if (< k 0) (if (= mode 0) 0 (if (= mode 1) (+ k n) -1))
      (if (< k n) k (if (= mode 0) (- n 1) (if (= mode 1) (- k n) -1)))))
(define (cuda--st-at a y x h w mode cv)
  (let ((yy (cuda--edge y h mode)) (xx (cuda--edge x w mode)))
    (if (< yy 0) cv (if (< xx 0) cv (array-ref a yy xx)))))
(define (cuda--st-cols a k i j di dj kw ri rj h w mode cv acc)
  (if (< dj kw)
      (cuda--st-cols a k i j di (+ dj 1) kw ri rj h w mode cv
		     (+ acc (* (array-ref k di dj) (cuda--st-at a (+ i (- di ri)) (+ j (- dj rj)) h w mode cv))))
      acc))
(define (cuda--st-rows a k i j di kh kw ri rj h w mode cv acc)
  (if (< di kh)
      (cuda--st-rows a k i j (+ di 1) kh kw ri rj h w mode cv (cuda--st-cols a k i j di 0 kw ri rj h w mode cv acc))
      acc))
(define (cuda--stencil i j a k out h w kh kw mode cv z)
  (array-set! out i j (cuda--st-rows a k i j 0 kh kw (quotient kh 2) (quotient kw 2) h w mode cv z)))
(define (cuda-stencil2d! out a w mode . c)
  (cuda--rank! "cuda-stencil2d!" a 2)
  (cuda--rank! "cuda-stencil2d!" w 2)
  (let* ((t (cuda--tsym a)) (kh (array-dim w 0)) (kw (array-dim w 1))
	 (h (array-dim a 0)) (wd (array-dim a 1))
	 (m (case mode ((clamp) 0) ((wrap) 1) ((constant) 2) (else (error "cuda-stencil2d!: mode is clamp, wrap or constant" mode))))
	 (cv (if (pair? c) (exact->inexact (car c)) 0.0)))
    (if (not (memq t '(float32 float64))) (error "cuda-stencil2d!: needs a float32 or float64 array" a))
    (if (not (eq? t (cuda--tsym w))) (error "cuda-stencil2d!: the weights must have the array's element type" w))
    (if (or (even? kh) (even? kw)) (error "cuda-stencil2d!: the weights need odd extents" kh kw))
    (if (and (= m 1) (or (> (quotient kh 2) h) (> (quotient kw 2) wd))) (error "cuda-stencil2d!: wrap needs the array at least as large as the stencil radius"))
    (let ((wk (if (and (eq? cuda-stencil-weights 'const) (<= (* kh kw 8) 65536)) (list 'const t (list kh kw)) (list 'array t))))
      (cuda-launch-indexed! (cuda--kernel (list 'stencil t (car wk) kh kw)
			      (lambda () (cuda-compile-indexed cuda--stencil
				       (list (list 'array t) wk (list 'array t) '(scalar int32) '(scalar int32)
					     '(scalar int32) '(scalar int32) '(scalar int32) (list 'scalar t) (list 'scalar t)))))
			    (list h wd) a w out h wd kh kw m cv 0.0))))

;;; scan: each chunk scans itself and records its total; one thread scans the totals (exclusive);
;;; every element then combines its chunk's offset on the LEFT, so a non-commutative op keeps order.
;;; The op is called by name from the kernel.  + * min max are named directly and their kernels kept
;;; for good; any other procedure is bound to the op name of one of cuda-scan-cache-size slots, and
;;; the least recently used slot is given up (its kernels to the collector) when all are taken.
(define cuda-scan-cache-size 8)
(define cuda--scan-builtins (list (list + '+ "b0") (list * '* "b1") (list min 'min "b2") (list max 'max "b3")))
(define cuda--scan-pool '())                 ;;; ((op type slot kernels) ...), most recently used first
(define (cuda--scan-compile tag o t)
  (let* ((nm (lambda (x) (string->symbol (string-append "cuda--scan" tag x))))
	 (run (nm "run")) (k1 (nm "chunk")) (k2 (nm "tot")) (k3 (nm "fix"))
	 (ev (lambda (x) (eval x (interaction-environment)))))
    (ev `(define (,run a out i hi acc ex)
	   (if (< i hi)
	       (let ((nx (,o acc (array-ref a i))))
		 (array-set! out i (if (= ex 1) acc nx))
		 (,run a out (+ i 1) hi nx ex))
	       acc)))
    (ev `(define (,k1 c a out tot n ch e ex)
	   (let* ((lo (* c ch)) (hi (min n (+ lo ch)))) (if (< lo n) (array-set! tot c (,run a out lo hi e ex))))))
    (ev `(define (,k2 c tot offs nc e) (,run tot offs 0 nc e 1)))
    (ev `(define (,k3 i out offs ch) (array-set! out i (,o (array-ref offs (quotient i ch)) (array-ref out i)))))
    (let ((at (list 'array t)) (st (list 'scalar t)))
      (list (cuda-compile-indexed (ev k1) (list at at at '(scalar int32) '(scalar int32) st '(scalar int32)))
	    (cuda-compile-indexed (ev k2) (list at at '(scalar int32) st))
	    (cuda-compile-indexed (ev k3) (list at at '(scalar int32)))))))
(define (cuda--scan-free-slot)
  (let loop ((k 0))
    (cond ((>= k cuda-scan-cache-size)
	   (let ((old (list-ref cuda--scan-pool (- (length cuda--scan-pool) 1))))
	     (set! cuda--scan-pool (filter (lambda (e) (not (eq? e old))) cuda--scan-pool))
	     (caddr old)))
	  ((any (lambda (e) (= (caddr e) k)) cuda--scan-pool) (loop (+ k 1)))
	  (else k))))
(define (cuda--scan-kernels op t)
  (let ((b (assq op cuda--scan-builtins)))
    (if b
	(cuda--kernel (list 'scan (cadr b) t) (lambda () (cuda--scan-compile (caddr b) (cadr b) t)))
	(let ((e (find (lambda (e) (and (eq? (car e) op) (eq? (cadr e) t))) cuda--scan-pool)))
	  (if e
	      (begin (set! cuda--scan-pool (cons e (filter (lambda (x) (not (eq? x e))) cuda--scan-pool)))
		     (cadddr e))
	      (let* ((slot (cuda--scan-free-slot))
		     (tag (string-append "p" (number->string slot)))
		     (o (string->symbol (string-append "cuda--scan" tag "op"))))
		(eval (list 'define o (list 'quote op)) (interaction-environment))
		(let ((ks (cuda--scan-compile tag o t)))
		  (set! cuda--scan-pool (cons (list op t slot ks) cuda--scan-pool))
		  ks)))))))
(define (cuda-scan! out a op identity . ex)
  (cuda--rank! "cuda-scan!" a 1)
  (let* ((t (cuda--tsym a)) (n (array-dim a 0)) (nc (max 1 (cuda--nchunks n)))
	 (exc (if (and (pair? ex) (car ex)) 1 0)))
    (if (not (eq? t (cuda--tsym out))) (error "cuda-scan!: out must have a's element type" out))
    (let ((ks (cuda--scan-kernels op t))
	  (tot (cuda--scratch 'scan-tot t (list nc))) (offs (cuda--scratch 'scan-offs t (list nc))))
      (cuda-launch-indexed! (car ks) nc a out tot n cuda-chunk identity exc)
      (cuda-launch-indexed! (cadr ks) 1 tot offs nc identity)
      (cuda-launch-indexed! (caddr ks) n out offs cuda-chunk))))

;;; [P90 T4] LIBRARY BINDINGS -- precompiled NVIDIA libraries on GPU arrays (they take device
;;; pointers).  NPP and VPI are opened on first use; where one is not installed its procedures raise.
;;;   (cuda-blas-transpose! out a)        cuBLAS geam; float32 or float64
;;;   (cuda-npp-filter! out a w)          NPP; float32; the same sum as (cuda-stencil2d! out a w 'clamp)
;;;   (cuda-npp-argmax a)                 NPP; index of a largest element of a rank-1 float32 array
;;;   (cuda-vpi-convolve! out a w border) VPI; float32; border 'zero or 'clamp; w at most 11 x 11
;;;   array-matmul! on three GPU arrays runs cuBLAS on them in place, with no copies
(define (cuda-blas-transpose! out a) (%cuda-blas-transpose out a))
(define (cuda-npp-filter! out a w) (%cuda-npp-filter out a w))
(define (cuda-npp-argmax a) (%cuda-npp-argmax a))
(define (cuda-vpi-convolve! out a w border)
  (%cuda-vpi-convolve out a w (case border ((zero) 0) ((clamp) 1) (else (error "cuda-vpi-convolve!: border is zero or clamp" border)))))

;;; ---------------------------------------------------------------------------------------------
;;; [P90 T6] AUTOMATIC DISPATCH.  array-map! array-fill! array-scale! array-add! array-mul!
;;; array-copy! array-sum array-dot and array-matmul! choose the GPU or the CPU on every call, by
;;; size, so a program written for the CPU uses the GPU where that is faster and nowhere else.
;;;   (cuda-dispatch! on?)                  automatic dispatch on (the default) or off
;;;   (cuda-dispatch?)                      whether it is on
;;;   (cuda-dispatch-threshold op where)    the size at or above which op runs on the GPU; where is
;;;                                         'gpu (every array a GPU array) or 'host (any other call)
;;;   (cuda-dispatch-threshold! op where n) set it; n #f means never
;;;   (cuda-dispatch-count)                 calls run on the GPU so far -- for tests
;;; Size is the element count, except for array-matmul!, where it is the multiply-adds m*k*n.
;;; Element-wise results are identical on either side.  Integer sums are exact on either side.  Float
;;; sums and dot products add in a different order on the GPU and can differ in the last bits; a
;;; float32 result is accumulated in float64 and rounded on both.  Integer dot products always run
;;; on the CPU.  array-map! runs on the CPU when f does not compile for the GPU; that is decided once
;;; per f and element types, for the last cuda-map-cache-size procedures.
;;; ---------------------------------------------------------------------------------------------
(define cuda--have-gpu (guard (e (#t #f)) (> (cuda-device-count) 0)))
(define cuda--dispatch-on #t)
(define cuda--dispatch-n 0)
(define cuda-map-cache-size 16)
;;; (op host gpu): the measured crossovers, Jetson Orin Nano, clocks pinned, perf-cuda run
;;; 20261130_134725 (rows t6-*).  #f: the GPU won at no size up to 3,000,000 elements, the largest
;;; three host arrays that fit the payload heap.
(define cuda--thr
  (list (list 'array-map!    100     10)      (list 'array-fill!   #f      1000000)
        (list 'array-scale!  #f      1000000) (list 'array-add!    1000000 300000)
        (list 'array-mul!    1000000 300000)  (list 'array-copy!   3000000 300000)
        (list 'array-sum     1000000 1000000) (list 'array-dot     1000000 1000000)
        (list 'array-matmul! 2097152 16777216)))
(define (cuda--thr-cell op where who)
  (let ((e (assq op cuda--thr)))
    (if (not e) (error (string-append who ": not a dispatched operation") op))
    (case where ((host) (cdr e)) ((gpu) (cddr e)) (else (error (string-append who ": where is host or gpu") where)))))
(define (cuda-dispatch-threshold op where) (car (cuda--thr-cell op where "cuda-dispatch-threshold")))
(define (cuda--matmul-sync!)
  (let ((f (lambda (n) (if (and cuda--dispatch-on cuda--have-gpu n) n -1))))
    (%cuda-matmul-min (f (cuda-dispatch-threshold 'array-matmul! 'host)) (f (cuda-dispatch-threshold 'array-matmul! 'gpu)))))
(define (cuda-dispatch-threshold! op where n)
  (if (not (or (not n) (and (exact-integer? n) (>= n 0)))) (error "cuda-dispatch-threshold!: n is a count or #f" n))
  (set-car! (cuda--thr-cell op where "cuda-dispatch-threshold!") n)
  (cuda--matmul-sync!))
(define (cuda-dispatch! on) (set! cuda--dispatch-on (if on #t #f)) (cuda--matmul-sync!))
(define (cuda-dispatch?) cuda--dispatch-on)
(define (cuda-dispatch-count) (+ cuda--dispatch-n (%cuda-matmul-gpu-count)))
(define (cuda--go? op n arrs)
  (and cuda--dispatch-on cuda--have-gpu
       (let ((t (cuda-dispatch-threshold op (if (cuda--all-gpu? arrs) 'gpu 'host)))) (and t (>= n t)))))
(define (cuda--all-gpu? arrs) (or (null? arrs) (and (cuda-array? (car arrs)) (cuda--all-gpu? (cdr arrs)))))
(define (cuda--ran!) (set! cuda--dispatch-n (+ cuda--dispatch-n 1)))
(define (cuda--same? a b) (and (= (array-type a) (array-type b)) (equal? (array-shape a) (array-shape b))))
(define (cuda--f32 x) (array-ref (make-float32-vector 1 x) 0))
(define (cuda--flatv a) (if (= (array-rank a) 1) a (array--flat a)))
;;; The CPU versions, taken by cuda--dispatch-install! (array.scm calls it once it has loaded).
(define cuda--cpu-map! #f) (define cuda--cpu-fill! #f) (define cuda--cpu-scale! #f) (define cuda--cpu-add! #f)
(define cuda--cpu-mul! #f) (define cuda--cpu-copy! #f) (define cuda--cpu-sum #f) (define cuda--cpu-dot #f)
;;; the kernels, written as ordinary procedures
(define (cuda--k-add x y) (+ x y))
(define (cuda--k-mul x y) (* x y))
(define (cuda--k-id x) x)
(define (cuda--k-fill i a v) (array-set! a i v))
(define (cuda--k-scale i a s) (array-set! a i (* (array-ref a i) s)))
(define (cuda--ew-kernel name proc types out)
  (cuda--kernel (list name types) (lambda () (cuda-compile proc types out))))
(define (cuda--scalar-ok? t v)
  (if (memq t '(int32 int64))
      (and (exact-integer? v) (if (eq? t 'int32) (and (>= v -2147483648) (< v 2147483648)) #t))
      (real? v)))
(define (cuda--scalar-op name proc a v)
  (let* ((t (cuda--tsym a)) (f (cuda--flatv a)))
    (cuda-launch-indexed! (cuda--kernel (list name t)
			    (lambda () (cuda-compile-indexed proc (list (list 'array t) (list 'scalar t)))))
			  (array-size a) f (if (memq t '(float32 float64)) (exact->inexact v) v))))
(define (cuda--array-fill! a v)
  (if (and (array? a) (cuda--go? 'array-fill! (array-size a) (list a)) (cuda--scalar-ok? (cuda--tsym a) v))
      (begin (cuda--ran!) (cuda--scalar-op 'fill cuda--k-fill a v))
      (cuda--cpu-fill! a v)))
(define (cuda--array-scale! a s)
  (if (and (array? a) (cuda--go? 'array-scale! (array-size a) (list a)) (cuda--scalar-ok? (cuda--tsym a) s))
      (begin (cuda--ran!) (cuda--scalar-op 'scale cuda--k-scale a s))
      (cuda--cpu-scale! a s)))
(define (cuda--binop name op proc cpu a b)
  (if (and (array? a) (array? b) (cuda--same? a b) (cuda--go? op (array-size a) (list a b)))
      (let ((t (cuda--tsym a)))
	(cuda--ran!)
	(cuda-launch! (cuda--ew-kernel name proc (list t t) t) a a b))
      (cpu a b)))
(define (cuda--array-add! a b) (cuda--binop 'add 'array-add! cuda--k-add cuda--cpu-add! a b))
(define (cuda--array-mul! a b) (cuda--binop 'mul 'array-mul! cuda--k-mul cuda--cpu-mul! a b))
(define (cuda--array-copy! dst src)
  (if (and (array? dst) (array? src) (cuda--same? dst src) (cuda--go? 'array-copy! (array-size dst) (list dst src)))
      (let ((t (cuda--tsym dst)))
	(cuda--ran!)
	(cuda-launch! (cuda--ew-kernel 'copy cuda--k-id (list t) t) dst src))
      (cuda--cpu-copy! dst src)))
;;; sums: int32 and int64 accumulate in int64, float32 and float64 in float64
(define (cuda--acc t) (if (memq t '(int32 int64)) 'int64 'float64))
(define (cuda--sum-kernel t)
  (cuda--kernel (list 'sum t)
    (lambda () (cuda-compile-reduce cuda--k-add (cuda--acc t) (if (memq t '(int32 int64)) 0 0.0) cuda--k-id (list t)))))
(define (cuda--array-sum a)
  (if (and (array? a) (cuda--go? 'array-sum (array-size a) (list a)))
      (let* ((t (cuda--tsym a)) (r (begin (cuda--ran!) (cuda-reduce (cuda--sum-kernel t) (cuda--flatv a)))))
	(if (eq? t 'float32) (cuda--f32 r) r))
      (cuda--cpu-sum a)))
(define (cuda--array-dot a b)
  (let ((t (and (array? a) (cuda--tsym a))))
    (if (and (memq t '(float32 float64)) (array? b) (cuda--same? a b) (= (array-rank a) 1)
	     (cuda--go? 'array-dot (array-size a) (list a b)))
	(let ((r (begin (cuda--ran!)
			(cuda-reduce (cuda--kernel (list 'dot t)
				       (lambda () (cuda-compile-reduce cuda--k-add 'float64 0.0 cuda--k-mul (list t t))))
				     a b))))
	  (if (eq? t 'float32) (cuda--f32 r) r))
	(cuda--cpu-dot a b))))
;;; array-map!: (f types) -> kernel, or #f when f does not compile; most recent first
(define cuda--map-cache '())
(define (cuda--map-kernel f types out-t)
  (let loop ((c cuda--map-cache) (prev #f))
    (cond ((null? c)
	   (let ((k (guard (e (#t #f)) (cuda-compile f types out-t))))
	     (set! cuda--map-cache (cons (list f (cons out-t types) k) cuda--map-cache))
	     (if (> (length cuda--map-cache) cuda-map-cache-size)
		 (set-cdr! (list-tail cuda--map-cache (- cuda-map-cache-size 1)) '()))
	     k))
	  ((and (eq? (car (car c)) f) (equal? (cadr (car c)) (cons out-t types)))
	   (if prev (begin (set-cdr! prev (cdr c)) (set! cuda--map-cache (cons (car c) cuda--map-cache))))
	   (caddr (car c)))
	  (else (loop (cdr c) c)))))
(define (cuda--array-map! f out . ins)
  (if (and (procedure? f) (array? out) (pair? ins) (cuda--go? 'array-map! (array-size out) (cons out ins)))
      (begin
	(array--same-shape! "array-map!" out ins)
	(let ((k (cuda--map-kernel f (map cuda--tsym ins) (cuda--tsym out))))
	  (if k
	      (begin (cuda--ran!) (apply cuda-launch! k (cuda--flatv out) (map cuda--flatv ins)) out)
	      (apply cuda--cpu-map! f out ins))))
      (apply cuda--cpu-map! f out ins)))
(define (cuda--dispatch-install!)
  (when (and have-Cuda (not cuda--cpu-sum))
    (set! cuda--cpu-map! array-map!)     (set! array-map! cuda--array-map!)
    (set! cuda--cpu-fill! array-fill!)   (set! array-fill! cuda--array-fill!)
    (set! cuda--cpu-scale! array-scale!) (set! array-scale! cuda--array-scale!)
    (set! cuda--cpu-add! array-add!)     (set! array-add! cuda--array-add!)
    (set! cuda--cpu-mul! array-mul!)     (set! array-mul! cuda--array-mul!)
    (set! cuda--cpu-copy! array-copy!)   (set! array-copy! cuda--array-copy!)
    (set! cuda--cpu-dot array-dot)       (set! array-dot cuda--array-dot)
    (set! cuda--cpu-sum array-sum)       (set! array-sum cuda--array-sum)
    (cuda--matmul-sync!)))
(if (defined? 'array-map!) (cuda--dispatch-install!))   ;;; Cuda.scm loaded after array.scm

;;; BACKSTOP DRAIN (P90 5.5): the existing loop chain, time-bounded.  The demand drain inside every
;;; allocating cuda- call carries correctness; this returns dead GPU memory -- which on a Jetson IS
;;; system memory -- when the program has stopped calling CUDA.  Linux setup.scm defines no `loop`,
;;; so on a Linux CUDA build this defines a minimal one.
(define cuda-drain-budget-us 200)
(if (defined? 'cuda-drain!)
    (if (defined? 'loop)
	(set! loop (let ((inner loop)) (lambda () (inner) (cuda-drain! cuda-drain-budget-us))))
	(define loop (lambda () (cuda-drain! cuda-drain-budget-us)))))
