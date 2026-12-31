#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Localization
{
	enum class Language
	{
		English,
		Chinese,
	};

	[[nodiscard]] Language CurrentLanguage() noexcept;
	[[nodiscard]] std::uint64_t Revision() noexcept;
	void SetLanguage(Language language) noexcept;
	[[nodiscard]] Language ParseLanguage(std::string_view code, Language fallback = Language::Chinese) noexcept;
	[[nodiscard]] const char* LanguageCode(Language language) noexcept;
	[[nodiscard]] bool IsChinese() noexcept;

	[[nodiscard]] std::string_view Translate(std::string_view english);
	[[nodiscard]] std::string Tr(std::string_view english);
	[[nodiscard]] std::string TranslateDynamic(std::string_view english);
	[[nodiscard]] std::string TranslateMarkup(std::string_view markup);
}
