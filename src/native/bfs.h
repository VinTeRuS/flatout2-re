// FlatOut 2 bfs1 archives (format: tools/bfs.py). Reads the player's own archives; nothing of the game is stored here.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace native {

// Reads a file ("data/scripts/langame.bed", any case, / or \) from the game's archives. The archives are the ones
// listed in <game dir>/filesystem then <game dir>/patch, the last one wins (as in the game).
bool BfsRead(const char* path, std::vector<uint8_t>& out);
// Same for one archive file.
bool BfsReadFrom(const std::string& archive, const char* path, std::vector<uint8_t>& out);
// Writes an uncompressed archive with the given files (paths relative to the game root, lower case).
bool BfsWrite(const std::string& out_path, const std::vector<std::pair<std::string, std::string>>& files);

}  // namespace native
