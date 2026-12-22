#include "game_config.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <utility>

namespace dq8 {
namespace {
std::string trimmed(const std::string &text) {
    const size_t first = text.find_first_not_of(" \t\r");
    if (first == std::string::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1u);
}

// The value's offset in `line` when it sets `key`.
size_t valueOffset(const std::string &line, const std::string &key) {
    const size_t equals = line.find('=');
    if (equals == std::string::npos || trimmed(line.substr(0u, equals)) != key)
        return std::string::npos;
    return equals + 1u;
}
} // namespace

GameConfig::GameConfig(std::string path) : m_path(std::move(path)) {
    std::ifstream file(m_path);
    for (std::string line; std::getline(file, line);)
        m_lines.push_back(line);
}

std::string GameConfig::get(const std::string &key, const std::string &fallback) const {
    for (const std::string &line : m_lines)
        if (const size_t value = valueOffset(line, key); value != std::string::npos)
            return trimmed(line.substr(value));
    return fallback;
}

int GameConfig::getInt(const std::string &key, int fallback) const {
    const std::string text = get(key);
    char *end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    return end == text.c_str() ? fallback : static_cast<int>(value);
}

void GameConfig::set(const std::string &key, const std::string &value) {
    for (std::string &line : m_lines)
        if (const size_t offset = valueOffset(line, key); offset != std::string::npos) {
            if (trimmed(line.substr(offset)) != value) {
                line = key + "=" + value;
                m_changed = true;
            }
            return;
        }
    m_lines.push_back(key + "=" + value);
    m_changed = true;
}

bool GameConfig::save() {
    if (!m_changed || m_path.empty())
        return true;
    // Through a second file: the console can lose power at any moment.
    const std::string temporary = m_path + ".new";
    {
        std::ofstream file(temporary, std::ios::trunc);
        for (const std::string &line : m_lines)
            file << line << '\n';
        file.flush();
        if (!file) {
            std::fprintf(stderr, "[dq8] cannot write %s\n", temporary.c_str());
            return false;
        }
    }
    if (std::rename(temporary.c_str(), m_path.c_str()) != 0) {
        // Windows does not rename over an existing file.
        std::remove(m_path.c_str());
        if (std::rename(temporary.c_str(), m_path.c_str()) != 0) {
            std::fprintf(stderr, "[dq8] cannot write %s\n", m_path.c_str());
            return false;
        }
    }
    m_changed = false;
    return true;
}

} // namespace dq8
