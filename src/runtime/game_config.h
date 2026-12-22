// dq8.conf: the player's settings as key=value lines, read at start and
// written back by the in-game menu.
#pragma once

#include <string>
#include <vector>

namespace dq8 {

class GameConfig {
public:
    // A missing file is an empty one; it is created by the first save().
    // Without a path nothing is kept.
    explicit GameConfig(std::string path);

    std::string get(const std::string &key, const std::string &fallback = {}) const;
    int getInt(const std::string &key, int fallback) const;
    void set(const std::string &key, const std::string &value);
    // Writes the file if anything changed. Lines it does not know, comments
    // included, stay as they were.
    bool save();

private:
    std::string m_path;
    std::vector<std::string> m_lines;
    bool m_changed = false;
};

} // namespace dq8
