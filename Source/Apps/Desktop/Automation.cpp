#include "Apps/Desktop/Automation.hpp"
#include "Apps/Desktop/Localization.hpp"

#include "Apps/Desktop/Platform/Window.hpp"
#include "Apps/Desktop/Session.hpp"
#include "Apps/Desktop/Settings.hpp"
#include "Apps/Desktop/State.hpp"
#include "Apps/Desktop/Windows/DumpWindow.hpp"
#include "Apps/Desktop/Windows/EngineConfigDialog.hpp"
#include "Apps/Desktop/Windows/HelloWindow.hpp"
#include "Apps/Desktop/Windows/ScriptWindow.hpp"
#include "Core/Base/PathText.hpp"
#include "Mcp/McpServer.hpp"
#include "Core/Base/Logger.hpp"
#include "Mcp/McpTools.hpp"
#include "Script/DecryptionScript.hpp"
#include "Script/Export/CppExporter.hpp"
#include "Script/LuaCompletion.hpp"
#include "Script/Repair/DumpRepair.hpp"
#include "Script/ScriptEngine.hpp"

#include <RmlUi/Core/StringUtilities.h>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace
{
	constexpr int minimumPort = 1024;
	constexpr int maximumPort = 65535;

	struct SessionCopy
	{
		EngineConfig config;
		std::optional<DumpRepair::Problem> problem;
		EngineSetup setup;
	};

	struct ToolCallState
	{
		uint64_t callNumber = 0;
		std::optional<const Process*> process;
		std::optional<ScriptEngine::GameContext> game;
		std::list<SessionCopy> sessions;
	};

	std::unique_ptr<ScriptEngine> scriptEngine;
	std::unique_ptr<McpServer> mcpServer;
	Rml::String mcpError;

	using Clock = std::chrono::steady_clock;

	constexpr auto toolDisplayTime = std::chrono::milliseconds(1500);

	Rml::String shownTool;
	Clock::time_point lastToolActivity;

	ToolCallState toolCall;

	std::unique_ptr<Engine> toolEngine;
	const Engine* copiedEngine = nullptr;
	uint64_t copiedGeneration = 0;

	Engine* ToolEngine()
	{
		const auto* sessionEngine = Session::GetEngine();
		const auto generation = Session::DumpGeneration();

		if (sessionEngine != copiedEngine || generation != copiedGeneration)
		{
			toolEngine = sessionEngine ? sessionEngine->Copy() : nullptr;
			copiedEngine = sessionEngine;
			copiedGeneration = generation;
		}

		return toolEngine.get();
	}

	ToolCallState& CurrentToolCall()
	{
		const auto callNumber = mcpServer->StartedCalls();

		if (toolCall.callNumber != callNumber)
			toolCall = { .callNumber = callNumber };

		return toolCall;
	}

	const Process* AttachedProcess()
	{
		auto& process = CurrentToolCall().process;

		if (!process)
			mcpServer->RunWhenPolled([&process] { process = State::process ? &*State::process : nullptr; });

		return *process;
	}

	ScriptEngine::GameContext CurrentGame()
	{
		auto& game = CurrentToolCall().game;
		if (game)
			return *game;

		mcpServer->RunWhenPolled([&game]
		{
			const bool hasGame = !Session::IsBusy() && Session::HasDump() && Session::GetEngine();

			game = hasGame ? ScriptEngine::GameContext{ ToolEngine(), &Session::Database(), Session::DumpGeneration() } : ScriptEngine::GameContext{};
		});

		return *game;
	}

	std::expected<std::string, std::string> ApplyFix(const DumpRepair::Fix& fix)
	{
		std::expected<std::string, std::string> applied;
		mcpServer->RunWhenPolled([&] { applied = Session::ApplyFix(fix); });

		return applied;
	}

	bool ContinueDump(const bool ignoreProblem)
	{
		bool isContinued = false;
		mcpServer->RunWhenPolled([&] { isContinued = DumpWindow::Continue(ignoreProblem); });

		return isContinued;
	}

	void ReloadConfig()
	{
		mcpServer->RunWhenPolled([]
		{
			if (!State::process)
				return;

			Session::LoadConfigFor(*State::process);
			State::Model().DirtyAllVariables();
		});
	}

	const char* ConfigSourceName(const Session::ConfigSource source)
	{
		switch (source)
		{
		case Session::ConfigSource::None: return "none";
		case Session::ConfigSource::Loaded: return "loaded";
		case Session::ConfigSource::Created: return "created";
		case Session::ConfigSource::Unreadable: return "unreadable";
		}

		return "none";
	}

	std::expected<std::string, std::string> ConnectInjectedDll()
	{
		std::expected<std::string, std::string> result;
		mcpServer->RunWhenPolled([&] { result = HelloWindow::ConnectInjectedDllCore(); });
		return result;
	}

	std::string DefaultProjectName(const std::string& processName)
	{
		const auto stem = PathText::FromUtf8(processName).stem();

		return stem.empty() ? std::string("Game") : PathText::ToUtf8(stem);
	}

	std::expected<std::string, std::string> StartDumpFromMcp(const bool ignoreProblem, const std::string& requestedProject)
	{
		std::expected<std::string, std::string> result;

		mcpServer->RunWhenPolled([&]
		{
			if (Session::IsBusy())
			{
				result = std::unexpected("A dump or export is already running.");
				return;
			}

			if (EngineConfigDialog::IsFinding())
			{
				result = std::unexpected("Wait for offset search to finish.");
				return;
			}

			if (!State::process)
			{
				result = std::unexpected("No process is attached. Connect the injected DLL or attach to a process first.");
				return;
			}

			if (!Session::CanDump())
			{
				result = std::unexpected("No usable engine config is loaded for the attached process.");
				return;
			}

			const auto projectName = Rml::StringUtilities::StripWhitespace(requestedProject);

			if (Session::ProjectDirectory().empty())
			{
				const auto name = projectName.empty() ? DefaultProjectName(State::process->Name()) : projectName;
				const auto created = HelloWindow::CreateProjectDirectory(name);

				if (!created)
				{
					result = std::unexpected(created.error());
					return;
				}
			}
			else if (!projectName.empty())
			{
				const auto currentName = State::projectName.empty() ? PathText::ToUtf8(Session::ProjectDirectory().filename()) : std::string(State::projectName);

				if (currentName != projectName)
				{
					result = std::unexpected("A different project is already selected. Close it before starting another project.");
					return;
				}
			}

			State::projectCreated = true;
			Logger::Log(LogLevel::Info, "MAIN", "Target application: %s", State::process->Name().c_str());
			DumpWindow::Start(ignoreProblem);

			result = std::format("Dump started for {}. Call get_dump_status to follow it.", State::process->Name());
		});

		return result;
	}

	bool CancelDump()
	{
		bool cancelled = false;
		mcpServer->RunWhenPolled([&] { cancelled = DumpWindow::Cancel(); });
		return cancelled;
	}

	McpTools::SessionContext ReadSession(std::list<SessionCopy>& sessions)
	{
		McpTools::SessionContext context;
		context.allowsConfigDownloads = Settings::dumpspaceDownloads;
		context.configDirectory = Session::ConfigDirectory();
		context.projectDirectory = Session::ProjectDirectory();
		context.projectsDirectory = Session::ProjectsDirectory();
		context.projectCreated = State::projectCreated;
		context.projectName = State::projectName;
		context.screen = State::screen;
		context.reloadConfig = &ReloadConfig;
		context.connectInjectedDll = &ConnectInjectedDll;
		context.startDump = &StartDumpFromMcp;
		context.cancelDump = &CancelDump;

		if (Session::IsBusy())
		{
			const auto& progress = Session::Progress();
			const auto steps = progress.Steps();
			const auto activity = steps.empty() ? std::string() : " " + steps.back().text + ".";
			const bool cancelRequested = progress.cancelRequested.load();

			context.busy = true;
			context.cancelRequested = cancelRequested;
			context.status = std::format("Working: step {} of 4, {} of {}.{}{}", progress.phase.load() + 1, progress.done.load(), progress.total.load(), activity, cancelRequested ? " Cancellation requested." : "");

			return context;
		}

		context.configPath = Session::ConfigPath();
		context.configSource = ConfigSourceName(Session::GetConfigSource());
		context.configReady = Session::IsConfigReady();
		context.canDump = Session::CanDump();
		context.hasDump = Session::HasDump();
		context.dumpPaused = Session::DumpProblem() != nullptr;

		auto& session = sessions.emplace_back();
		context.engine = ToolEngine();

		session.config = context.engine ? context.engine->Config() : Session::Config();

		context.config = &session.config;

		if (const auto* problem = Session::DumpProblem())
		{
			session.problem = *problem;
			session.setup = Session::DumpSetup();

			context.problem = &*session.problem;
			context.setup = &session.setup;
			context.applyFix = &ApplyFix;
			context.continueDump = &ContinueDump;
		}

		if (!Session::HasDump())
			return context;

		context.database = &Session::Database();
		context.names = context.engine ? &context.engine->Names().CachedNames() : &Session::Names();
		context.exportOptions = Settings::exportOptions;

		return context;
	}

	McpTools::SessionContext CurrentSession()
	{
		auto& sessions = CurrentToolCall().sessions;

		McpTools::SessionContext context;
		mcpServer->RunWhenPolled([&] { context = ReadSession(sessions); });

		return context;
	}

	Rml::String McpAddress()
	{
		return std::format("http://127.0.0.1:{}/mcp", mcpServer ? mcpServer->Port() : 0);
	}

	void ApplyMcpSetting()
	{
		mcpError.clear();

		if (!Settings::mcpEnabled)
		{
			mcpServer->Stop();
			return;
		}

		if (Settings::mcpPort < minimumPort || Settings::mcpPort > maximumPort)
		{
			mcpServer->Stop();
			mcpError = Localization::IsChinese() ? std::format("端口必须介于 {} 和 {} 之间。", minimumPort, maximumPort) : std::format("The port has to be between {} and {}.", minimumPort, maximumPort);
			return;
		}

		const auto port = static_cast<uint16_t>(Settings::mcpPort);

		if (mcpServer->IsRunning() && mcpServer->Port() == port)
			return;

		if (!mcpServer->Start(port))
			mcpError = Localization::IsChinese() ? std::format("无法监听端口 {}。可能被其他程序占用。", port) : std::format("Couldn't listen on port {}. Another program may be using it.", port);
	}

	void DirtyMcpStatus()
	{
		State::Dirty("mcp_running");
		State::Dirty("mcp_status");
		State::Dirty("mcp_error");
	}

	void UpdateShownTool()
	{
		const auto now = Clock::now();
		auto runningTool = mcpServer ? mcpServer->RunningTool() : std::string();

		if (!runningTool.empty())
			lastToolActivity = now;
		else if (now - lastToolActivity < toolDisplayTime)
			return;

		if (runningTool == shownTool)
			return;

		shownTool = std::move(runningTool);
		State::Dirty("mcp_tool");
	}

	std::unique_ptr<ScriptEngine> CreateScriptEngine()
	{
		const Process* process = State::process ? &*State::process : nullptr;
		const bool hasGame = !Session::IsBusy() && Session::HasDump() && Session::GetEngine();

		const std::shared_ptr<Engine> engine = hasGame ? Session::GetEngine()->Copy() : nullptr;
		const auto game = hasGame ? ScriptEngine::GameContext{ engine.get(), &Session::Database(), Session::DumpGeneration() } : ScriptEngine::GameContext{};

		return std::make_unique<ScriptEngine>([process] { return process; }, [engine, game] { return game; });
	}

	std::expected<std::string, std::string> ExportScript(const std::string& source, const std::string& name)
	{
		const auto& config = Session::Config();
		const auto gWorldRva = Engine::ResolveRva(config, State::process ? &*State::process : nullptr, "GWorld");
		const auto* gWorldOffset = config.FindOffset("GWorld");

		const auto written = CppExporter::Write(source, Session::Database(), Session::ProjectDirectory(), { CppExporter::ScriptName(name), gWorldRva, gWorldOffset ? gWorldOffset->module : std::string(), true, true });

		if (!written)
			return std::unexpected(written.error());

		std::string text = "Wrote:\n";

		for (const auto& path : *written)
			text += State::DisplayPath(path) + "\n";

		return text;
	}

	std::filesystem::path UsedDecryption()
	{
		const auto& script = Session::Config().decryptionScript;

		return script.empty() ? std::filesystem::path() : DecryptionScript::ResolvePath(script, Session::ConfigDirectory()).lexically_normal();
	}

	std::string ConfigPathText(const std::filesystem::path& path)
	{
		const auto relativePath = path.lexically_normal().lexically_relative(Session::ConfigDirectory().lexically_normal());

		return (relativePath.empty() ? path : relativePath).generic_string();
	}

	bool UseDecryption(const std::filesystem::path& path)
	{
		if (!State::process || Automation::RefuseWhileToolRuns())
			return false;

		if (Session::IsBusy())
		{
			State::ShowToast("Wait for the running task to finish");
			return false;
		}

		auto& config = Session::Config();

		config.decryptionScript = ConfigPathText(path);
		config.detectionDone = false;

		if (!Session::SaveConfig())
		{
			State::ShowToast("Couldn't save the engine config");
			return false;
		}

		State::Model().DirtyAllVariables();
		return true;
	}

	ScriptWindow::Suggestions Suggest(const std::string& source, const size_t cursor, const bool isDecryption)
	{
		const bool hasTypes = Session::HasDump() && !Session::IsBusy();
		auto found = LuaCompletion::Find(source, cursor, hasTypes ? &Session::Database() : nullptr, isDecryption);

		ScriptWindow::Suggestions suggestions{ .start = found.start, .canUseLibrary = found.canUseLibrary };
		suggestions.entries.reserve(found.entries.size());

		for (auto& entry : found.entries)
			suggestions.entries.push_back({ std::move(entry.name), std::move(entry.detail), std::move(entry.origin), std::move(entry.arguments) });

		return suggestions;
	}

	ScriptWindow::Task TestDecryption(const std::filesystem::path& path)
	{
		EngineSetup setup{ .config = Session::Config(), .configPath = Session::ConfigPath() };
		setup.config.decryptionScript = ConfigPathText(path);

		const auto progress = std::make_shared<DumpProgress>();

		const auto run = [process = &*State::process, setup, progress, configDirectory = Session::ConfigDirectory()]() mutable -> ScriptResult
		{
			const DumpProgress::Scope scope(*progress);

			const int firstLogEntry = Logger::GetEntryCount();
			const auto result = DumpRepair::SetUp(*process, setup, configDirectory, false, progress.get());
			const auto warnings = DumpRepair::ScriptWarningsSince(firstLogEntry);

			if (progress->IsCancelled())
				return { .stopped = true };

			if (result.problem)
				return { .error = "This script isn't enough yet. Nothing was changed.\n\n" + DumpRepair::Describe(*result.problem) + warnings };

			return { .succeeded = true, .output = "The setup works with this script, and every required check passes.\n\n" + EngineChecks::Describe(EngineChecks::Run(*result.engine)) + warnings };
		};

		const auto activity = [progress]
		{
			const auto steps = progress->Steps();

			return steps.empty() ? std::string("Testing") : steps.back().text;
		};

		return { .run = run, .stop = [progress] { progress->cancelRequested = true; }, .activity = activity };
	}
}

void Automation::Bind(Rml::DataModelConstructor& constructor)
{
	constructor.Bind("mcp_enabled", &Settings::mcpEnabled);
	constructor.Bind("mcp_port", &Settings::mcpPort);
	constructor.Bind("mcp_error", &mcpError);
	constructor.Bind("mcp_tool", &shownTool);

	constructor.BindFunc("mcp_running", [](Rml::Variant& value) { value = mcpServer && mcpServer->IsRunning(); });

	constructor.BindFunc("mcp_status", [](Rml::Variant& value)
	{
		if (!mcpError.empty())
			value = mcpError;
		else if (mcpServer && mcpServer->IsRunning())
			value = Rml::String(Localization::TranslateDynamic("Listening on " + McpAddress()));
		else
			value = Rml::String(Localization::Tr("Off"));
	});

	constructor.BindEventCallback("copy_mcp_address", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) { State::CopyText(McpAddress(), "Copied the MCP address"); });
}

void Automation::Initialize()
{
	ScriptWindow::SetHandlers({
		.createEngine = &CreateScriptEngine,
		.hasDump = &Session::HasDump,
		.exportScript = &ExportScript,
		.decryptionFolder = (Session::ConfigDirectory() / "Decryption").lexically_normal(),
		.usedDecryption = &UsedDecryption,
		.useDecryption = &UseDecryption,
		.testDecryption = &TestDecryption,
		.suggest = &Suggest,
	});

	scriptEngine = std::make_unique<ScriptEngine>(&AttachedProcess, &CurrentGame);
	mcpServer = std::make_unique<McpServer>();

	mcpServer->SetWakeCallback(&Window::Wake);
	McpTools::Register(*mcpServer, *scriptEngine, &AttachedProcess, &CurrentSession);
	mcpServer->RunToolsInBackground();

	ApplyMcpSetting();
	DirtyMcpStatus();
}

void Automation::Update(Rml::DataModelHandle model)
{
	if (mcpServer)
		mcpServer->Poll();

	UpdateShownTool();

	if (model.IsVariableDirty("mcp_enabled") || model.IsVariableDirty("mcp_port"))
	{
		ApplyMcpSetting();
		DirtyMcpStatus();
	}
}

void Automation::Shutdown()
{
	ScriptWindow::Shutdown();

	if (mcpServer)
		mcpServer->Close();

	mcpServer.reset();
	scriptEngine.reset();
	toolEngine.reset();
}

std::string Automation::ServerAddress()
{
	return std::format("http://127.0.0.1:{}/mcp", Settings::mcpPort);
}

bool Automation::EnableServer()
{
	if (Settings::mcpEnabled)
		return false;

	Settings::mcpEnabled = true;
	Settings::Save();

	State::Model().DirtyVariable("mcp_enabled");

	return true;
}

bool Automation::IsToolRunning()
{
	return mcpServer && !mcpServer->RunningTool().empty();
}

bool Automation::RefuseWhileToolRuns()
{
	if (ScriptWindow::IsRunning())
	{
		State::ShowToast("Stop the running script first");
		return true;
	}

	const auto runningTool = mcpServer ? mcpServer->RunningTool() : std::string();
	if (runningTool.empty())
		return false;

	State::ShowToast("Wait until the AI agent's " + runningTool + " finishes");
	return true;
}
