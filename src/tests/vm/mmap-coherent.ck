# -*- perl -*-
use strict;
use warnings;
use tests::tests;
check_expected (IGNORE_EXIT_CODES => 1, [<<'EOF']);
(mmap-coherent) begin
(mmap-coherent) open "sample.txt" #0
(mmap-coherent) mmap "sample.txt" #0 at 0x10000000
(mmap-coherent) open "sample.txt" #1
(mmap-coherent) mmap "sample.txt" #1 at 0x20000000
(mmap-coherent) write to mapping 0 seen in mapping 1
(mmap-coherent) end
EOF
pass;
