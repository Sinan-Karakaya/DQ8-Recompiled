#pragma once

#include <string>

namespace dq8
{
// Copies every file of at most a few megabytes out of an ISO 9660 disc image
// into outDir, keeping the disc's folders. Returns 0 on success.
int extractBootFiles(const std::string &isoPath, const std::string &outDir);
}
