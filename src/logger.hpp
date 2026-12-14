/*
obs-multiscene-stream
Copyright (C) 2026 obs-multiscene-stream contributors

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include <string>
#include <vector>

// Plugin-private log file next to the plugin config:
//   <OBS config>/plugin_config/obs-multiscene-stream/logs/obs-multiscene-stream.log
// Every obs_log() line of the plugin is mirrored there with a timestamp (the
// OBS log keeps getting them too), and the most recent lines are kept in
// memory for error reports. Thread-safe. Never receives stream keys: callers
// must not log secrets (SEC-2).
namespace mss_log {

void init();     // obs_module_load, before anything is logged
void shutdown(); // obs_module_unload

std::vector<std::string> recent(size_t max_lines);
std::string filePath();
std::string directory();

} // namespace mss_log
