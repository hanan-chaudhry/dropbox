/* Assumptions (copy into the report):
 *  - Sockets are blocking.
 *  - Only ONE thread ever reads or writes a given socket at a time
 *    (client-thread ownership), so no locking is needed here.
 */
KEY DESIGN POINT: read ONE BYTE at a time (recv(fd, &c, 1, 0)).   
Why: after a command line like "UPLOAD a.txt 2048\n" the socket   
holds the raw file bytes. If you recv a big chunk to find the '\n'
you swallow part of the file and the next recv_all comes up short.
Alternative: a per-connection buffered reader struct, which is    
faster but more code. Lines are <= MAX_LINE_LEN, so byte-at-a-time
is acceptable; say so in the report.

sudo sysctl -w vm.mmap_rnd_bits=28

\r would be dropped in recv_line()

Storage            rwlock protects stores[]
 └─ UserStore      mutex per user, protects used, reserved, nfiles, files[]
     └─ FileEntry  name, size, state ∈ {PENDING, READY}

Metadata is in memory and rebuilt from storage/<user>/ at startup, and leftover ~ temp files are deleted. It is not persisted separately, so disk is the single source of truth.

