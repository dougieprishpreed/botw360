// The game's data packs (tools/convert360/datapack.py): data/game.idx lists the files of content/ and aoc/, which are
// stored in data/game.000, game.001, ... (FAT32 takes files under 4 GB). With the index present, every path under
// <game>/content and <game>/aoc is answered from it, and a read is one read of the pack at the file's place: the
// console's drive opens a handful of large files instead of 53,000 small ones, and no directory is searched on it.
// Without the index (the test host's plain game folder) nothing changes.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace packfs {
void init(const std::string& game_root);
bool active();
// whether a host path lies in a packed tree: then stat, list and open are its only answers (no loose files there)
bool covers(const std::string& host);

struct Info {
    bool found = false, dir = false;
    uint64_t size = 0;
};
Info stat(const std::string& host);

struct Entry {
    std::string name;  // as the game names it
    bool dir = false;
    uint64_t size = 0;
};
bool list(const std::string& host, std::vector<Entry>& out);  // false: no such directory

int32_t open(const std::string& host);  // a file's number, or -1
uint64_t size(int32_t file);
size_t read(int32_t file, uint64_t pos, void* dst, size_t n);  // bytes read; short at the file's end
}  // namespace packfs
