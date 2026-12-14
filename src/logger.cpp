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

#include "logger.hpp"

#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>

namespace {

constexpr size_t kMaxFileBytes = 2 * 1024 * 1024; // rotate at 2 MiB
constexpr size_t kRecentLines = 300;

std::mutex g_mutex;
FILE *g_file = nullptr;
std::string g_dir;
std::string g_path;
std::deque<std::string> g_recent;

const char *level_name(int level)
{
	switch (level) {
	case LOG_ERROR:
		return "ERROR";
	case LOG_WARNING:
		return "WARN ";
	case LOG_INFO:
		return "INFO ";
	default:
		return "DEBUG";
	}
}

std::string timestamp()
{
	using namespace std::chrono;
	auto now = system_clock::now();
	std::time_t t = system_clock::to_time_t(now);
	int ms = (int)(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
	std::tm tm{};
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	char buf[40];
	std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
	char out[48];
	std::snprintf(out, sizeof(out), "%s.%03d", buf, ms);
	return out;
}

// caller holds g_mutex
void rotate_if_needed()
{
	if (g_path.empty() || os_get_file_size(g_path.c_str()) < (int64_t)kMaxFileBytes)
		return;
	std::string old_path = g_dir + "/obs-multiscene-stream.1.log";
	os_unlink(old_path.c_str());
	os_rename(g_path.c_str(), old_path.c_str());
}

} // namespace

extern "C" void mss_log_line(int level, const char *message)
{
	if (!message)
		return;
	std::string line = timestamp() + " [" + level_name(level) + "] " + message;

	std::lock_guard<std::mutex> lock(g_mutex);
	g_recent.push_back(line);
	while (g_recent.size() > kRecentLines)
		g_recent.pop_front();

	if (g_file) {
		std::fputs(line.c_str(), g_file);
		std::fputc('\n', g_file);
		std::fflush(g_file); // keep the file useful even after a crash
	}
}

namespace mss_log {

void init()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_file)
		return;

	char *dir = obs_module_config_path("logs");
	if (!dir)
		return;
	// portable OBS returns a relative path: make it absolute so reports
	// and "Open Log Folder" work from any working directory
	char *abs = os_get_abs_path_ptr(dir);
	g_dir = abs ? abs : dir;
	bfree(abs);
	bfree(dir);
	os_mkdirs(g_dir.c_str());
	g_path = g_dir + "/obs-multiscene-stream.log";

	rotate_if_needed();
	g_file = os_fopen(g_path.c_str(), "ab");
	if (g_file) {
		std::string header = "\n===== " + timestamp() + " session start: " + PLUGIN_NAME + " " +
				     PLUGIN_VERSION + ", OBS " + obs_get_version_string() + " =====\n";
		std::fputs(header.c_str(), g_file);
		std::fflush(g_file);
	}
}

void shutdown()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_file) {
		std::fputs((timestamp() + " [INFO ] session end\n").c_str(), g_file);
		std::fclose(g_file);
		g_file = nullptr;
	}
}

std::vector<std::string> recent(size_t max_lines)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	size_t n = std::min(max_lines, g_recent.size());
	return std::vector<std::string>(g_recent.end() - (std::ptrdiff_t)n, g_recent.end());
}

std::string filePath()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_path;
}

std::string directory()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_dir;
}

} // namespace mss_log
