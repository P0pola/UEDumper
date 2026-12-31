#pragma once

#include <RmlUi/Core/DataModelHandle.h>

#include <cstdint>
#include <expected>
#include <string>

namespace HelloWindow
{
	void Bind(Rml::DataModelConstructor& constructor);

	void Update(Rml::DataModelHandle model);

	void AttachProcess(uint32_t processId);

	[[nodiscard]] std::expected<std::string, std::string> AttachProcessCore(uint32_t processId);

	[[nodiscard]] std::expected<std::string, std::string> ConnectInjectedDllCore();

	[[nodiscard]] std::expected<std::string, std::string> CreateProjectDirectory(const std::string& name);

	void Reset();
}
