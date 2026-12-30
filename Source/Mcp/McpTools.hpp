#pragma once

#include "Core/Engine/EngineConfig.hpp"
#include "Core/Export/ExportOptions.hpp"
#include "Mcp/McpServer.hpp"
#include "Script/Repair/DumpRepair.hpp"
#include "Script/ScriptEngine.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>

namespace McpTools
{
	struct SessionContext
	{
		bool busy = false;
		bool hasDump = false;
		bool dumpPaused = false;
		bool cancelRequested = false;
		bool configReady = false;
		bool canDump = false;
		bool projectCreated = false;
		std::string status;
		std::string screen;
		std::string projectName;
		std::string configSource;
		bool allowsConfigDownloads = false;
		Engine* engine = nullptr;
		const EngineConfig* config = nullptr;
		const Reflection::Database* database = nullptr;
		const std::unordered_map<uint32_t, std::string>* names = nullptr;
		std::filesystem::path projectDirectory;
		std::filesystem::path projectsDirectory;
		std::filesystem::path configDirectory;
		std::filesystem::path configPath;
		ExportOptions exportOptions;
		std::function<void()> reloadConfig;
		const DumpRepair::Problem* problem = nullptr;
		const EngineSetup* setup = nullptr;
		std::function<std::expected<std::string, std::string>(const DumpRepair::Fix& fix)> applyFix;
		std::function<bool(bool ignoreProblem)> continueDump;
		std::function<std::expected<std::string, std::string>()> connectInjectedDll;
		std::function<std::expected<std::string, std::string>(bool ignoreProblem, const std::string& projectName)> startDump;
		std::function<bool()> cancelDump;
	};

	using SessionProvider = std::function<SessionContext()>;

	void Register(McpServer& server, ScriptEngine& scriptEngine, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	void RegisterDumpTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	void RegisterRepairTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	void RegisterCodeTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	void RegisterRuntimeTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	void RegisterObjectTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider);

	[[nodiscard]] const Process& RequireProcess(const ScriptEngine::ProcessProvider& processProvider);

	[[nodiscard]] const Reflection::Database& RequireDatabase(const SessionContext& context);

	[[nodiscard]] uint64_t ParseAddress(const nlohmann::json& value);
}
