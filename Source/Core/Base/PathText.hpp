#pragma once

#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>

namespace PathText
{
	[[nodiscard]] inline std::filesystem::path FromUtf8(const std::string_view text)
	{
		std::u8string utf8;
		utf8.resize(text.size());
		std::memcpy(utf8.data(), text.data(), text.size());

		return std::filesystem::path(utf8);
	}

	[[nodiscard]] inline std::string ToUtf8(const std::filesystem::path& path)
	{
		const auto utf8 = path.generic_u8string();

		std::string text;
		text.resize(utf8.size());
		std::memcpy(text.data(), utf8.data(), utf8.size());

		return text;
	}
}
