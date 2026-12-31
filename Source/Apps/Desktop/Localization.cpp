#pragma once

#include "Apps/Desktop/Localization.hpp"

#include "Apps/Desktop/UiFiles.hpp"
#include "Core/Base/Logger.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{
	struct StringLess
	{
		using is_transparent = void;

		bool operator()(const std::string_view left, const std::string_view right) const noexcept { return left < right; }
	};

	struct Dictionary
	{
		std::map<std::string, std::string, StringLess> text;
		std::vector<std::pair<std::string, std::string>> prefixes;
		std::vector<std::pair<std::string, std::string>> suffixes;
	};

	Localization::Language currentLanguage = Localization::Language::Chinese;
	std::uint64_t languageRevision = 0;

	void LoadSection(const toml::table& root, const std::string_view name, std::vector<std::pair<std::string, std::string>>& target)
	{
		const auto* section = root[name].as_table();
		if (!section)
			return;

		for (const auto& [key, node] : *section)
		{
			if (const auto value = node.value<std::string>())
				target.emplace_back(key.str(), *value);
		}

		std::ranges::sort(target, [](const auto& left, const auto& right) { return left.first.size() > right.first.size(); });
	}

	Dictionary LoadDictionary()
	{
		Dictionary dictionary;

		const auto* file = UiFiles::Find("Localization/zh.toml");
		if (!file)
		{
			Logger::Log(LogLevel::Warning, "LOCALIZATION", "The embedded Chinese translation file is missing");
			return dictionary;
		}

		const auto parsed = toml::parse(file->contents);
		if (!parsed)
		{
			Logger::Log(LogLevel::Warning, "LOCALIZATION", "The embedded Chinese translation file could not be parsed");
			return dictionary;
		}

		const auto& root = parsed.table();

		if (const auto* text = root["text"].as_table())
		{
			for (const auto& [key, node] : *text)
			{
				if (const auto value = node.value<std::string>())
					dictionary.text.emplace(std::string(key.str()), *value);
			}
		}

		LoadSection(root, "prefix", dictionary.prefixes);
		LoadSection(root, "suffix", dictionary.suffixes);
		return dictionary;
	}

	const Dictionary& GetDictionary()
	{
		static const Dictionary dictionary = LoadDictionary();
		return dictionary;
	}

	bool IsSpace(const char character)
	{
		return std::isspace(static_cast<unsigned char>(character)) != 0;
	}

	bool WasTranslated(const std::string_view original, const std::string_view translated)
	{
		return !original.empty() && (translated.data() != original.data() || translated.size() != original.size());
	}

	std::string TranslatePlainSegment(const std::string_view segment)
	{
		size_t begin = 0;
		while (begin < segment.size() && IsSpace(segment[begin]))
			begin++;

		size_t end = segment.size();
		while (end > begin && IsSpace(segment[end - 1]))
			end--;

		if (begin == end)
			return std::string(segment);

		const auto core = segment.substr(begin, end - begin);
		const auto translated = Localization::Translate(core);
		if (!WasTranslated(core, translated))
			return std::string(segment);

		std::string result;
		result.reserve(segment.size() + translated.size());
		result.append(segment.substr(0, begin));
		result.append(translated);
		result.append(segment.substr(end));
		return result;
	}

	std::string TranslateExpression(const std::string_view expression)
	{
		std::string result;
		result.reserve(expression.size());

		for (size_t index = 0; index < expression.size();)
		{
			if (expression[index] != '\'')
			{
				result.push_back(expression[index++]);
				continue;
			}

			const size_t end = expression.find('\'', index + 1);
			if (end == std::string_view::npos)
			{
				result.append(expression.substr(index));
				break;
			}

			const auto literal = expression.substr(index + 1, end - index - 1);
			const auto translated = Localization::Translate(literal);

			result.push_back('\'');
			result.append(WasTranslated(literal, translated) ? translated : literal);
			result.push_back('\'');
			index = end + 1;
		}

		return result;
	}

	std::string TranslateTextContent(const std::string_view content)
	{
		if (content.find("{{") == std::string_view::npos)
			return TranslatePlainSegment(content);

		std::string result;
		size_t position = 0;

		while (position < content.size())
		{
			const size_t open = content.find("{{", position);
			if (open == std::string_view::npos)
			{
				result += TranslatePlainSegment(content.substr(position));
				break;
			}

			result += TranslatePlainSegment(content.substr(position, open - position));

			const size_t close = content.find("}}", open + 2);
			if (close == std::string_view::npos)
			{
				result.append(content.substr(open));
				break;
			}

			result += "{{";
			result += TranslateExpression(content.substr(open + 2, close - open - 2));
			result += "}}";
			position = close + 2;
		}

		return result;
	}

	std::string TranslateAttribute(const std::string_view name, const std::string_view value)
	{
		if (name == "title" || name == "placeholder")
			return TranslateTextContent(value);

		if (name == "data-attr-placeholder" && value.find('\'') != std::string_view::npos)
			return TranslateExpression(value);

		return std::string(value);
	}

	std::string TranslateTag(const std::string_view tag)
	{
		std::string result;
		result.reserve(tag.size());
		result.push_back(tag.front());

		size_t index = 1;
		if (index < tag.size() && tag[index] == '/')
		{
			result.push_back('/');
			index++;
		}

		while (index < tag.size() && !IsSpace(tag[index]) && tag[index] != '/' && tag[index] != '>')
			result.push_back(tag[index++]);

		while (index < tag.size())
		{
			if (tag[index] == '>')
			{
				result.append(tag.substr(index));
				break;
			}

			if (tag[index] == '/' && index + 1 < tag.size() && tag[index + 1] == '>')
			{
				result.append(tag.substr(index));
				break;
			}

			if (IsSpace(tag[index]))
			{
				result.push_back(tag[index++]);
				continue;
			}

			const size_t nameStart = index;
			while (index < tag.size() && !IsSpace(tag[index]) && tag[index] != '=' && tag[index] != '>' && tag[index] != '/')
				index++;

			if (index == nameStart)
			{
				result.push_back(tag[index++]);
				continue;
			}

			const auto name = tag.substr(nameStart, index - nameStart);
			result.append(name);

			while (index < tag.size() && IsSpace(tag[index]))
				result.push_back(tag[index++]);

			if (index >= tag.size() || tag[index] != '=')
				continue;

			result.push_back('=');
			index++;

			while (index < tag.size() && IsSpace(tag[index]))
				result.push_back(tag[index++]);

			if (index < tag.size() && (tag[index] == '"' || tag[index] == '\''))
			{
				const char quote = tag[index];
				result.push_back(quote);
				index++;

				const size_t valueStart = index;
				while (index < tag.size() && tag[index] != quote)
					index++;

				result += TranslateAttribute(name, tag.substr(valueStart, index - valueStart));

				if (index < tag.size())
					result.push_back(tag[index++]);
			}
			else
			{
				const size_t valueStart = index;
				while (index < tag.size() && !IsSpace(tag[index]) && tag[index] != '>')
					index++;

				result += TranslateAttribute(name, tag.substr(valueStart, index - valueStart));
			}
		}

		return result;
	}

	size_t FindTagEnd(const std::string_view markup, const size_t start)
	{
		char quote = 0;

		for (size_t index = start; index < markup.size(); index++)
		{
			const char character = markup[index];

			if (quote != 0)
			{
				if (character == quote)
					quote = 0;
				continue;
			}

			if (character == '"' || character == '\'')
			{
				quote = character;
				continue;
			}

			if (character == '>')
				return index;
		}

		return std::string_view::npos;
	}
}

namespace Localization
{
	Language CurrentLanguage() noexcept
	{
		return currentLanguage;
	}

	std::uint64_t Revision() noexcept
	{
		return languageRevision;
	}

	void SetLanguage(const Language language) noexcept
	{
		if (currentLanguage == language)
			return;

		currentLanguage = language;
		languageRevision++;
	}

	Language ParseLanguage(const std::string_view code, const Language fallback) noexcept
	{
		if (code.empty())
			return fallback;

		std::string lowered(code);
		std::ranges::transform(lowered, lowered.begin(), [](const unsigned char character) { return static_cast<char>(std::tolower(character)); });

		if (lowered.starts_with("zh") || lowered.starts_with("cn") || lowered.starts_with("chinese"))
			return Language::Chinese;

		if (lowered.starts_with("en") || lowered.starts_with("english"))
			return Language::English;

		return fallback;
	}

	const char* LanguageCode(const Language language) noexcept
	{
		return language == Language::Chinese ? "zh" : "en";
	}

	bool IsChinese() noexcept
	{
		return currentLanguage == Language::Chinese;
	}

	std::string_view Translate(const std::string_view english)
	{
		if (currentLanguage != Language::Chinese || english.empty())
			return english;

		const auto& dictionary = GetDictionary();
		const auto found = dictionary.text.find(english);
		return found != dictionary.text.end() ? std::string_view(found->second) : english;
	}

	std::string Tr(const std::string_view english)
	{
		return std::string(Translate(english));
	}

	std::string TranslateDynamic(const std::string_view english)
	{
		if (currentLanguage != Language::Chinese || english.empty())
			return std::string(english);

		const auto translated = Translate(english);
		if (WasTranslated(english, translated))
			return std::string(translated);

		const auto& dictionary = GetDictionary();

		for (const auto& [prefix, replacement] : dictionary.prefixes)
		{
			if (!english.starts_with(prefix))
				continue;

			const auto remainder = english.substr(prefix.size());
			std::string result;
			result.reserve(replacement.size() + remainder.size());
			result += replacement;
			result += TranslateDynamic(remainder);
			return result;
		}

		for (const auto& [suffix, replacement] : dictionary.suffixes)
		{
			if (!english.ends_with(suffix))
				continue;

			const auto beginning = english.substr(0, english.size() - suffix.size());
			std::string result;
			result.reserve(replacement.size() + beginning.size());
			result += TranslateDynamic(beginning);
			result += replacement;
			return result;
		}

		return std::string(english);
	}

	std::string TranslateMarkup(const std::string_view markup)
	{
		if (currentLanguage != Language::Chinese)
			return std::string(markup);

		std::string result;
		result.reserve(markup.size() + markup.size() / 4);

		for (size_t index = 0; index < markup.size();)
		{
			if (markup[index] != '<')
			{
				const size_t next = markup.find('<', index);
				const size_t end = next == std::string_view::npos ? markup.size() : next;
				result += TranslateTextContent(markup.substr(index, end - index));
				index = end;
				continue;
			}

			if (markup.substr(index).starts_with("<!--"))
			{
				const size_t end = markup.find("-->", index + 4);
				if (end == std::string_view::npos)
				{
					result.append(markup.substr(index));
					break;
				}

				result.append(markup.substr(index, end + 3 - index));
				index = end + 3;
				continue;
			}

			const size_t end = FindTagEnd(markup, index + 1);
			if (end == std::string_view::npos)
			{
				result.append(markup.substr(index));
				break;
			}

			result += TranslateTag(markup.substr(index, end + 1 - index));
			index = end + 1;
		}

		return result;
	}
}
