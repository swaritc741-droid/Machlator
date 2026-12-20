// Reads of large game archives on an SD card, put in order.
//
// A game written for a Mac's SSD reads its archives from several threads at once: small pieces of scenery one after
// another on one thread, whole textures of 2 to 5 MB on others. On an SD card the kernel's I/O scheduler (BFQ) then
// serves the large reads first and the small ones wait 80 ms each: measured 0.8 MB/s of small reads beside two threads
// of large ones, 19 MB/s without them (Baldur's Gate 3, 2026-12-16: scenery missing for minutes). Here one thread
// reads for all of them: small reads first, large ones in parts between them. It only fills the page cache; the
// game's own read follows and finds its data there, so what the game gets, errors included, never depends on this.
#pragma once

#include <cstddef>
#include <cstdio>

namespace machlator::darwin {

// After a successful fopen for reading: takes the file when it is large and on an SD / MMC card.
void sd_reads_opened(FILE* f, const char* mode);
void sd_reads_closed(FILE* f);  // before fclose
// Before an fread of `bytes`: returns once they are in the page cache (at once when they are, or the file is not ours).
void sd_reads_before_fread(FILE* f, size_t bytes);
// Before an fseek / fseeko: stdio reads the block around an unaligned target itself.
void sd_reads_before_fseek(FILE* f, long long off, int whence);

}  // namespace machlator::darwin
