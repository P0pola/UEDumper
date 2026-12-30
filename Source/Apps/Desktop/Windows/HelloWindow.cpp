#include "Apps/Desktop/Windows/HelloWindow.hpp"

#include "Core/Base/Logger.hpp"
#include "Core/Base/PathText.hpp"
#include "Apps/Desktop/Localization.hpp"
#include "Core/System/MemoryProvider.hpp"
#include "Apps/Desktop/Automation.hpp"
#include "Apps/Desktop/Session.hpp"
#include "Apps/Desktop/Settings.hpp"
#include "Apps/Desktop/Workspace.hpp"
#include "Apps/Desktop/State.hpp"
#include "Apps/Desktop/Windows/DumpWindow.hpp"
#include "Apps/Desktop/Windows/EngineConfigDialog.hpp"

#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <format>

namespace
{
	Rml::String projectInput;
	Rml::String projectError;
	bool createdProjectFolder = false;
	Rml::String processMode = "name";
	bool processIdInHex = true;
	Rml::String processValue;
	Rml::String processError;

	bool CanCreateProject()
	{
		return !Rml::StringUtilities::StripWhitespace(projectInput).empty();
	}

	bool IsDigitString(const Rml::String& text, const bool allowHex)
	{
		return std::ranges::all_of(text, [allowHex](const char character) { return allowHex ? std::isxdigit(static_cast<unsigned char>(character)) : std::isdigit(static_cast<unsigned char>(character)); });
	}

	void CreateProject(Rml::DataModelHandle model, Rml::Event&, const Rml::VariantList&)
	{
		const auto created = HelloWindow::CreateProjectDirectory(projectInput);

		if (!created)
		{
			projectError = Localization::TranslateDynamic(created.error());
			model.DirtyVariable("project_error");
			return;
		}

		projectError.clear();
		model.DirtyAllVariables();
	}

	void ChangeProject(Rml::DataModelHandle model, Rml::Event&, const Rml::VariantList&)
	{
		if (Session::IsBusy())
		{
			State::ShowToast("Wait for the running task to finish");
			return;
		}

		if (createdProjectFolder)
		{
			std::error_code errorCode;
			std::filesystem::remove(Session::ProjectDirectory(), errorCode);
		}

		createdProjectFolder = false;
		projectInput = State::projectName;

		Session::SetProjectDirectory({});
		State::projectName.clear();
		State::projectCreated = false;

		model.DirtyAllVariables();
	}

	void FindProcess(Rml::DataModelHandle model, Rml::Event&, const Rml::VariantList&)
	{
		const auto value = Rml::StringUtilities::StripWhitespace(processValue);
		const bool useProcessId = processMode == "pid";

		model.DirtyVariable("process_error");

		if (value.empty())
		{
			processError = Localization::TranslateDynamic(useProcessId ? "Enter a process ID." : "Enter the name of the game executable.");
			return;
		}

		if (useProcessId && !IsDigitString(value, processIdInHex))
		{
			processError = Localization::TranslateDynamic(processIdInHex ? "Use hexadecimal digits only." : "Use decimal digits only.");
			return;
		}

		uint32_t processId = 0;

		if (useProcessId)
		{
			const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), processId, processIdInHex ? 16 : 10);

			if (error != std::errc())
			{
				processError = Localization::TranslateDynamic("That process ID is too large.");
				return;
			}
		}
		else
		{
			processId = Process::Find(value);

			if (!processId)
			{
				processError = Localization::TranslateDynamic("No running process is called " + value + ".");
				return;
			}
		}

		HelloWindow::AttachProcess(processId);
	}

	void ChangeProcess(Rml::DataModelHandle model, Rml::Event&, const Rml::VariantList&)
	{
		if (Session::IsBusy() || EngineConfigDialog::IsFinding())
		{
			State::ShowToast("Wait for the running task to finish");
			return;
		}

		if (Automation::RefuseWhileToolRuns())
			return;

		Session::DetachProcess();
		processError.clear();

		model.DirtyAllVariables();

		Logger::Log(LogLevel::Info, "MEMORY", "Detached from the game");
	}

	void ConnectInjectedDll(Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&)
	{
		if (Session::IsBusy() || EngineConfigDialog::IsFinding())
		{
			State::ShowToast("Wait for the running task to finish");
			return;
		}

		if (Automation::RefuseWhileToolRuns())
			return;

		(void)HelloWindow::ConnectInjectedDllCore();
	}

	void StartDump(Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&)
	{
		if (!State::projectCreated || !Session::CanDump() || Session::IsBusy() || EngineConfigDialog::IsFinding())
			return;

		if (Automation::RefuseWhileToolRuns())
			return;

		Logger::Log(LogLevel::Info, "MAIN", "Target application: %s", State::process->Name().c_str());

		DumpWindow::Start();
	}
}

void HelloWindow::Bind(Rml::DataModelConstructor& constructor)
{
	constructor.Bind("project_input", &projectInput);
	constructor.Bind("project_error", &projectError);
	constructor.Bind("process_mode", &processMode);
	constructor.Bind("process_hex", &processIdInHex);
	constructor.Bind("process_value", &processValue);
	constructor.Bind("process_error", &processError);

	constructor.BindFunc("can_create", [](Rml::Variant& value) { value = CanCreateProject(); });
	constructor.BindFunc("can_dump", [](Rml::Variant& value) { value = State::projectCreated && Session::CanDump(); });
	constructor.BindFunc("config_unreadable", [](Rml::Variant& value) { value = Session::GetConfigSource() == Session::ConfigSource::Unreadable; });

	constructor.BindFunc("process_placeholder", [](Rml::Variant& value)
	{
		if (processMode == "name")
			value = Rml::String("UEGame-Win64-Shipping.exe");
		else
			value = Rml::String(processIdInHex ? "4A2C" : "18988");
	});

	constructor.BindEventCallback("create_project", &CreateProject);
	constructor.BindEventCallback("change_project", &ChangeProject);
	constructor.BindEventCallback("find_process", &FindProcess);
	constructor.BindEventCallback("connect_injected_dll", &ConnectInjectedDll);
	constructor.BindEventCallback("change_process", &ChangeProcess);
	constructor.BindEventCallback("start_dump", &StartDump);
}

void HelloWindow::Update(Rml::DataModelHandle model)
{
	if (model.IsVariableDirty("project_input"))
		model.DirtyVariable("can_create");

	if (model.IsVariableDirty("process_mode") || model.IsVariableDirty("process_hex"))
		model.DirtyVariable("process_placeholder");
}

void HelloWindow::Reset()
{
	createdProjectFolder = false;
	projectInput.clear();
	projectError.clear();
	processValue.clear();
	processError.clear();
}

void HelloWindow::AttachProcess(const uint32_t processId)
{
	if (Automation::RefuseWhileToolRuns())
		return;

	(void)AttachProcessCore(processId);
}

std::expected<std::string, std::string> HelloWindow::AttachProcessCore(const uint32_t processId)
{
	if (Session::IsBusy() || EngineConfigDialog::IsFinding())
		return std::unexpected("Wait for the running task to finish");

	auto attached = Process::Attach(processId);

	if (!attached)
	{
		const auto error = std::string(Process::Describe(attached.error()));
		processError = Localization::TranslateDynamic(error);
		State::Model().DirtyVariable("process_error");

		Logger::Log(LogLevel::Error, "MEMORY", "Couldn't attach to PID %u: %s", processId, error.c_str());
		return std::unexpected(error);
	}

	processError.clear();

	const bool hadProject = Session::HasDump() || Session::GetEngine() != nullptr;

	if (hadProject)
	{
		Session::CloseProject();
		State::projectName.clear();
		State::projectCreated = false;
		State::offline = false;
	}

	State::process = std::move(*attached);
	Session::LoadConfigFor(*State::process);

	std::string offsetsWarning;

	if (MemoryProvider::IsInjectedDllMode())
	{
		std::string offsetsError;

		if (Session::ImportProviderOffsets(offsetsError))
			Logger::Log(LogLevel::Info, "MEMORY", "Imported engine offsets from the injected UEMenu DLL");
		else
		{
			offsetsWarning = offsetsError;
			Logger::Log(LogLevel::Warning, "MEMORY", "%s", offsetsError.c_str());
		}
	}

	if (hadProject)
		State::SetScreen("start");
	else
		State::Model().DirtyAllVariables();

	const auto& mainModule = State::process->MainModule();

	Logger::Log(LogLevel::Info, "MEMORY", "Attached to %s (PID %s)", State::process->Name().c_str(), Workspace::Hex(processId, 5).c_str());
	Logger::Log(LogLevel::Info, "MEMORY", "Main module %s at %s, size %s", mainModule.name.c_str(), Workspace::Hex(mainModule.baseAddress, 12).c_str(), Workspace::Hex(mainModule.size).c_str());

	auto summary = std::format("Attached to {} (PID {}).", State::process->Name(), processId);

	if (!offsetsWarning.empty())
		summary += " " + offsetsWarning;

	return summary;
}

std::expected<std::string, std::string> HelloWindow::ConnectInjectedDllCore()
{
	const auto fail = [](std::string message) -> std::expected<std::string, std::string>
	{
		processError = Localization::TranslateDynamic(message);
		State::Model().DirtyVariable("process_error");
		return std::unexpected(std::move(message));
	};

	if (Session::IsBusy() || EngineConfigDialog::IsFinding())
		return fail("Wait for the running task to finish");

	const auto previousProvider = Settings::memoryProvider;

	if (!MemoryProvider::Configure("dll"))
		return fail("The injected DLL provider isn't available on this platform.");

	const auto processes = Process::List();

	if (processes.empty())
	{
		MemoryProvider::Configure(previousProvider);
		return fail("No game with an injected UEMenu DLL was found.");
	}

	const auto& selected = processes.front();
	const auto attached = AttachProcessCore(selected.processId);

	if (!attached)
	{
		MemoryProvider::Configure(previousProvider);
		return std::unexpected(attached.error());
	}

	Settings::memoryProvider = "dll";
	Settings::Save();

	processError.clear();
	State::Model().DirtyAllVariables();

	return std::format("Connected to {} (PID {}) through the injected UEMenu DLL. {}", selected.name, selected.processId, *attached);
}

std::expected<std::string, std::string> HelloWindow::CreateProjectDirectory(const std::string& name)
{
	if (Session::IsBusy() || EngineConfigDialog::IsFinding())
		return std::unexpected("Wait for the running task to finish");

	const auto trimmed = Rml::StringUtilities::StripWhitespace(name);

	if (trimmed.empty())
		return std::unexpected("Enter a project name.");

	const bool hasInvalidCharacter = std::ranges::any_of(trimmed, [](const unsigned char character)
	{
		return character < 0x20 || character == '<' || character == '>' || character == ':' || character == '"' || character == '/' || character == '\\' || character == '|' || character == '?' || character == '*';
	});

	if (hasInvalidCharacter || trimmed == "." || trimmed == ".." || trimmed.back() == ' ' || trimmed.back() == '.')
		return std::unexpected("Couldn't create the folder. The project may already exist, or the name isn't a valid folder name.");

	const auto directory = Session::ProjectsDirectory() / PathText::FromUtf8(trimmed);

	std::error_code errorCode;
	createdProjectFolder = std::filesystem::create_directories(directory, errorCode);

	if (errorCode)
		return std::unexpected("Couldn't create the folder: " + errorCode.message());

	if (!std::filesystem::is_directory(directory, errorCode) || errorCode)
		return std::unexpected("Couldn't create the folder. The project may already exist, or the name isn't a valid folder name.");

	Session::SetProjectDirectory(directory);
	State::projectName = trimmed;
	State::projectCreated = true;

	State::Model().DirtyAllVariables();

	Logger::Log(LogLevel::Info, "ENGINESETTINGS", "Created project folder %s", State::ProjectFolder().c_str());

	return std::string(trimmed);
}
