#pragma once

#include "Core/Base/TextHelpers.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace McpValueTools
{
	inline std::string JsonDump(const nlohmann::json& value)
	{
		return value.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	inline std::string Trim(const std::string_view text)
	{
		size_t begin = 0;
		size_t end = text.size();

		while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
			begin++;

		while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
			end--;

		return std::string(text.substr(begin, end - begin));
	}

	inline std::string HexText(const std::span<const uint8_t> bytes)
	{
		std::string text;

		for (size_t index = 0; index < bytes.size(); index++)
		{
			if (index)
				text += ' ';

			text += std::format("{:02X}", bytes[index]);
		}

		return text;
	}

	inline std::expected<std::vector<uint8_t>, std::string> ParseHexBytes(const std::string_view input, const size_t maximumBytes = 4096)
	{
		std::vector<uint8_t> bytes;
		int highNibble = -1;
		bool atTokenStart = true;

		for (size_t index = 0; index < input.size(); index++)
		{
			const auto character = static_cast<unsigned char>(input[index]);

			if (std::isspace(character) || character == ',' || character == ';' || character == ':')
			{
				if (highNibble >= 0)
					return std::unexpected("hex has an odd number of digits");

				atTokenStart = true;
				continue;
			}

			if (atTokenStart && character == '0' && index + 1 < input.size() && (input[index + 1] == 'x' || input[index + 1] == 'X'))
			{
				index++;
				atTokenStart = false;
				continue;
			}

			if (!std::isxdigit(character))
				return std::unexpected(std::format("hex contains an invalid character at position {}", index + 1));

			const uint8_t nibble = character >= '0' && character <= '9' ? static_cast<uint8_t>(character - '0') : static_cast<uint8_t>(std::tolower(character) - 'a' + 10);

			if (highNibble < 0)
				highNibble = nibble;
			else
			{
				if (bytes.size() >= maximumBytes)
					return std::unexpected(std::format("hex is longer than {} bytes", maximumBytes));

				bytes.push_back(static_cast<uint8_t>((highNibble << 4) | nibble));
				highNibble = -1;
			}

			atTokenStart = false;
		}

		if (highNibble >= 0)
			return std::unexpected("hex has an odd number of digits");

		if (bytes.empty())
			return std::unexpected("hex has no bytes");

		return bytes;
	}

	inline uint64_t BitMask(const int bits)
	{
		return bits == 64 ? UINT64_MAX : (uint64_t{ 1 } << bits) - 1;
	}

	inline uint64_t SignedMaximum(const int bits)
	{
		return bits == 64 ? static_cast<uint64_t>(INT64_MAX) : (uint64_t{ 1 } << (bits - 1)) - 1;
	}

	inline uint64_t SignedMagnitudeLimit(const int bits)
	{
		return bits == 64 ? (uint64_t{ 1 } << 63) : (uint64_t{ 1 } << (bits - 1));
	}

	inline std::expected<uint64_t, std::string> ParseIntegerBits(const nlohmann::json& value, const int bits, const bool isSigned)
	{
		const uint64_t mask = BitMask(bits);

		if (value.is_number_unsigned())
		{
			const uint64_t raw = value.get<uint64_t>();

			if (isSigned ? raw > SignedMaximum(bits) : raw > mask)
				return std::unexpected(std::format("value doesn't fit in a {}-bit {} integer", bits, isSigned ? "signed" : "unsigned"));

			return raw & mask;
		}

		if (value.is_number_integer())
		{
			const int64_t parsed = value.get<int64_t>();

			if (parsed < 0)
			{
				if (!isSigned)
					return std::unexpected(std::format("value doesn't fit in a {}-bit unsigned integer", bits));

				const uint64_t magnitude = 0 - static_cast<uint64_t>(parsed);

				if (magnitude > SignedMagnitudeLimit(bits))
					return std::unexpected(std::format("value doesn't fit in a {}-bit signed integer", bits));

				return (0 - magnitude) & mask;
			}

			if (isSigned ? static_cast<uint64_t>(parsed) > SignedMaximum(bits) : static_cast<uint64_t>(parsed) > mask)
				return std::unexpected(std::format("value doesn't fit in a {}-bit {} integer", bits, isSigned ? "signed" : "unsigned"));

			return static_cast<uint64_t>(parsed) & mask;
		}

		if (!value.is_string())
			return std::unexpected("value has to be a number or an integer string");

		auto text = Trim(value.get_ref<const std::string&>());
		if (text.empty())
			return std::unexpected("value is empty");

		bool negative = false;

		if (text.front() == '-' || text.front() == '+')
		{
			negative = text.front() == '-';
			text.erase(text.begin());
		}

		if (text.empty())
			return std::unexpected("value is empty");

		bool hexadecimal = false;

		if (text.starts_with("0x") || text.starts_with("0X"))
		{
			hexadecimal = true;
			text.erase(0, 2);
		}

		if (text.empty())
			return std::unexpected("value is empty");

		uint64_t parsed = 0;
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed, hexadecimal ? 16 : 10);

		if (error != std::errc() || end != text.data() + text.size())
			return std::unexpected("value isn't a valid integer");

		if (negative)
		{
			if (!isSigned || parsed > SignedMagnitudeLimit(bits))
				return std::unexpected(std::format("value doesn't fit in a {}-bit signed integer", bits));

			return (0 - parsed) & mask;
		}

		const uint64_t limit = isSigned && !hexadecimal ? SignedMaximum(bits) : mask;

		if (parsed > limit)
			return std::unexpected(std::format("value doesn't fit in a {}-bit {} integer", bits, isSigned ? "signed" : "unsigned"));

		return parsed & mask;
	}

	inline std::expected<bool, std::string> ParseBoolean(const nlohmann::json& value)
	{
		if (value.is_boolean())
			return value.get<bool>();

		if (value.is_number_integer())
		{
			const auto number = value.get<int64_t>();

			if (number == 0 || number == 1)
				return number != 0;
		}

		if (!value.is_string())
			return std::unexpected("value has to be true or false");

		const auto text = TextHelpers::Lowercase(Trim(value.get_ref<const std::string&>()));

		if (text == "true" || text == "1")
			return true;

		if (text == "false" || text == "0")
			return false;

		return std::unexpected("value has to be true or false");
	}

	inline std::expected<double, std::string> ParseFloating(const nlohmann::json& value)
	{
		if (value.is_number())
			return value.get<double>();

		if (!value.is_string())
			return std::unexpected("value has to be a number");

		const auto text = Trim(value.get_ref<const std::string&>());
		const auto lower = TextHelpers::Lowercase(text);

		if (lower == "nan")
			return std::numeric_limits<double>::quiet_NaN();

		if (lower == "inf" || lower == "+inf" || lower == "infinity" || lower == "+infinity")
			return std::numeric_limits<double>::infinity();

		if (lower == "-inf" || lower == "-infinity")
			return -std::numeric_limits<double>::infinity();

		double parsed = 0;
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed, std::chars_format::general);

		if (error != std::errc() || end != text.data() + text.size())
			return std::unexpected("value isn't a valid number");

		return parsed;
	}

	template <typename T>
	std::vector<uint8_t> NativeBytes(const T& value)
	{
		std::vector<uint8_t> bytes(sizeof(T));
		std::memcpy(bytes.data(), &value, sizeof(T));
		return bytes;
	}

	inline std::vector<uint8_t> RawIntegerBytes(const uint64_t value, const size_t size)
	{
		std::vector<uint8_t> bytes(size);

		for (size_t index = 0; index < size; index++)
			bytes[index] = static_cast<uint8_t>((value >> (index * 8)) & 0xFF);

		return bytes;
	}
}
