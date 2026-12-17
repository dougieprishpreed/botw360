#pragma once
// BOTW360_HEAP_WATCH=1: samples the game's sead heaps and logs their peak use (heapwatch.cpp).
namespace heapwatch {
void start();
void report();
}  // namespace heapwatch
