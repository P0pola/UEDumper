#include "Mcp/McpTools.hpp"
#include "Mcp/McpValueTools.hpp"

#include "Core/Base/Logger.hpp"
#include "Core/Base/PathText.hpp"
#include "Core/Base/Platform.hpp"
#include "Core/Base/TextHelpers.hpp"
#include "Core/Engine/Engine.hpp"
#include "Core/System/MemoryProvider.hpp"
#include "Core/System/MemoryProviderProtocol.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace
{
	using Json = nlohmann::json;
	using namespace McpValueTools;

	constexpr size_t maximumWriteSize = 4096;
	constexpr int defaultRegionLimit = 500;
	constexpr int maximumRegionLimit = 5000;
	constexpr int defaultFileLimit = 500;
	constexpr int maximumFileLimit = 2000;
	constexpr size_t maximumProjectScan = 20000;
	constexpr int64_t defaultProjectReadSize = 65536;
	constexpr int64_t maximumProjectReadSize = 1024 * 1024;

	std::expected<std::vector<uint8_t>, std::string> EncodeValue(const std::string& typeText, const Json& value)
	{
		const auto type = TextHelpers::Lowercase(Trim(typeText));

		if (type == "bool")
		{
			const auto parsed = ParseBoolean(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			return std::vector<uint8_t>{ static_cast<uint8_t>(*parsed ? 1 : 0) };
		}

		struct IntegerType
		{
			int bits;
			bool isSigned;
		};

		const std::optional<IntegerType> integerType = type == "u8"    ? std::optional(IntegerType{ 8, false })
													   : type == "u16" ? std::optional(IntegerType{ 16, false })
													   : type == "u32" ? std::optional(IntegerType{ 32, false })
													   : type == "u64" ? std::optional(IntegerType{ 64, false })
													   : type == "i8"  ? std::optional(IntegerType{ 8, true })
													   : type == "i16" ? std::optional(IntegerType{ 16, true })
													   : type == "i32" ? std::optional(IntegerType{ 32, true })
													   : type == "i64" ? std::optional(IntegerType{ 64, true })
																	   : std::nullopt;

		if (integerType)
		{
			const auto parsed = ParseIntegerBits(value, integerType->bits, integerType->isSigned);
			if (!parsed)
				return std::unexpected(parsed.error());

			return RawIntegerBytes(*parsed, static_cast<size_t>(integerType->bits / 8));
		}

		if (type == "f32" || type == "f64")
		{
			const auto parsed = ParseFloating(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			if (type == "f32")
				return NativeBytes(static_cast<float>(*parsed));

			return NativeBytes(*parsed);
		}

		return std::unexpected("type has to be bool, u8, u16, u32, u64, i8, i16, i32, i64, f32 or f64");
	}

	Json ProviderJson()
	{
		const auto status = MemoryProvider::ActiveStatus();
		const char* mode = status.configured ? (status.injectedDll ? "dll" : "network") : "native";

		return {
			{ "configured", status.configured },
			{ "mode", mode },
			{ "endpoint", status.endpoint },
			{ "connected", status.connected },
			{ "attachedProcessId", status.attachedProcessId },
			{
				"capabilities",
				{
					{ "modules", (status.capabilities & MemoryProviderProtocol::modulesCapability) != 0 },
					{ "regions", (status.capabilities & MemoryProviderProtocol::regionsCapability) != 0 },
					{ "write", (status.capabilities & MemoryProviderProtocol::writeCapability) != 0 },
					{ "findOffsets", (status.capabilities & MemoryProviderProtocol::findOffsetsCapability) != 0 },
				},
			},
		};
	}

	Json ProcessJson(const Process& process)
	{
		return {
			{ "processId", process.Id() },
			{ "name", process.Name() },
			{ "mainModule",
				{
					{ "name", process.MainModule().name },
					{ "path", process.MainModule().path },
					{ "base", std::format("0x{:X}", process.MainModule().baseAddress) },
					{ "size", std::format("0x{:X}", process.MainModule().size) },
				} },
		};
	}

	uint64_t ParseUnsignedArgument(const Json& value, const std::string_view name)
	{
		if (value.is_number_unsigned())
			return value.get<uint64_t>();

		if (value.is_number_integer())
		{
			const auto parsed = value.get<int64_t>();
			if (parsed < 0)
				throw std::runtime_error(std::string(name) + " can't be negative");

			return static_cast<uint64_t>(parsed);
		}

		try
		{
			return McpTools::ParseAddress(value);
		}
		catch (const std::exception& exception)
		{
			throw std::runtime_error(std::string(name) + ": " + exception.what());
		}
	}

	bool PathComponentEquals(const std::filesystem::path& left, const std::filesystem::path& right)
	{
		const auto leftText = PathText::ToUtf8(left);
		const auto rightText = PathText::ToUtf8(right);

#if UEDUMPER_WINDOWS
		return TextHelpers::EqualsIgnoreCase(leftText, rightText);
#else
		return leftText == rightText;
#endif
	}

	bool IsWithinRoot(const std::filesystem::path& root, const std::filesystem::path& target)
	{
		auto rootPart = root.begin();
		auto targetPart = target.begin();

		for (; rootPart != root.end(); ++rootPart, ++targetPart)
		{
			if (targetPart == target.end() || !PathComponentEquals(*rootPart, *targetPart))
				return false;
		}

		return true;
	}

	std::expected<std::filesystem::path, std::string> ResolveProjectPath(const std::filesystem::path& projectDirectory, const std::string& relativeText)
	{
		if (projectDirectory.empty())
			return std::unexpected("No project is open. Create a project or finish a dump first.");

		if (relativeText.find('\0') != std::string::npos)
			return std::unexpected("path contains a null character");

		const auto relative = relativeText.empty() ? std::filesystem::path() : PathText::FromUtf8(relativeText);

		if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
			return std::unexpected("path has to be relative to the project folder");

		for (const auto& component : relative)
		{
			if (component == "..")
				return std::unexpected("path can't contain ..");

#if UEDUMPER_WINDOWS
			if (PathText::ToUtf8(component).find(':') != std::string::npos)
				return std::unexpected("path contains an invalid ':' component");
#endif
		}

		std::error_code errorCode;
		const auto root = std::filesystem::weakly_canonical(projectDirectory, errorCode);
		if (errorCode)
			return std::unexpected("Couldn't resolve the project folder: " + errorCode.message());

		const auto target = std::filesystem::weakly_canonical(projectDirectory / relative, errorCode);
		if (errorCode)
			return std::unexpected("Couldn't resolve the project path: " + errorCode.message());

		if (!IsWithinRoot(root, target))
			return std::unexpected("path points outside the project folder");

		return target;
	}

	bool IsValidUtf8(const std::span<const uint8_t> bytes, const bool allowIncomplete)
	{
		for (size_t index = 0; index < bytes.size();)
		{
			const uint8_t first = bytes[index];

			if (first < 0x80)
			{
				index++;
				continue;
			}

			size_t needed = 0;
			uint8_t secondMinimum = 0x80;
			uint8_t secondMaximum = 0xBF;

			if (first >= 0xC2 && first <= 0xDF)
				needed = 1;
			else if (first == 0xE0)
			{
				needed = 2;
				secondMinimum = 0xA0;
			}
			else if ((first >= 0xE1 && first <= 0xEC) || (first >= 0xEE && first <= 0xEF))
				needed = 2;
			else if (first == 0xED)
			{
				needed = 2;
				secondMaximum = 0x9F;
			}
			else if (first == 0xF0)
			{
				needed = 3;
				secondMinimum = 0x90;
			}
			else if (first >= 0xF1 && first <= 0xF3)
				needed = 3;
			else if (first == 0xF4)
			{
				needed = 3;
				secondMaximum = 0x8F;
			}
			else
				return false;

			if (index + needed >= bytes.size())
				return allowIncomplete;

			const uint8_t second = bytes[index + 1];
			if (second < secondMinimum || second > secondMaximum)
				return false;

			for (size_t offset = 2; offset <= needed; offset++)
			{
				if (bytes[index + offset] < 0x80 || bytes[index + offset] > 0xBF)
					return false;
			}

			index += needed + 1;
		}

		return true;
	}
}

void McpTools::RegisterRuntimeTools(McpServer& server, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider)
{
	server.AddTool({
		"get_provider_status",
		"Shows the active memory provider: native Windows/Linux access, a network provider, or the injected UEMenu DLL, with connection state and supported capabilities.",
		{ { "type", "object" }, { "properties", Json::object() } },
		[](const Json&) -> McpToolResult { return { JsonDump(ProviderJson()) }; },
	});

	server.AddTool({
		"get_session_status",
		"Shows the full UEDumper session: the attached process, memory provider, project folder, config source and engine version, and whether a dump is not started, running, paused or finished.",
		{ { "type", "object" }, { "properties", Json::object() } },
		[processProvider, sessionProvider](const Json&) -> McpToolResult
	{
		const auto context = sessionProvider();
		const Process* process = processProvider();

		std::string dumpState = "not_started";

		if (context.busy)
			dumpState = "running";
		else if (context.dumpPaused)
			dumpState = "paused";
		else if (context.hasDump)
			dumpState = "finished";

		Json config;
		if (context.config)
		{
			config = {
				{ "engineVersion", context.config->VersionName() },
				{ "autoVersion", context.config->autoVersion },
				{ "versionFound", context.config->versionFound },
				{ "detectionDone", context.config->detectionDone },
			};
		}
		else
			config = nullptr;

		const Json result = {
			{ "screen", context.screen },
			{ "process", process ? ProcessJson(*process) : Json(nullptr) },
			{ "provider", ProviderJson() },
			{
				"project",
				{
					{ "created", context.projectCreated },
					{ "name", context.projectName },
					{ "directory", context.projectDirectory.empty() ? std::string() : PathText::ToUtf8(context.projectDirectory) },
				},
			},
			{
				"config",
				{
					{ "source", context.configSource },
					{ "path", context.configPath.empty() ? std::string() : PathText::ToUtf8(context.configPath) },
					{ "ready", context.configReady },
					{ "canDump", context.canDump },
					{ "current", std::move(config) },
				},
			},
			{
				"dump",
				{
					{ "state", dumpState },
					{ "busy", context.busy },
					{ "cancelRequested", context.cancelRequested },
					{ "paused", context.dumpPaused },
					{ "finished", context.hasDump && !context.busy && !context.dumpPaused },
					{ "status", context.status },
				},
			},
			{ "allowsConfigDownloads", context.allowsConfigDownloads },
		};

		return { JsonDump(result) };
	},
	});

	server.AddTool({
		"connect_injected_dll",
		"Finds a running game with an injected UEMenu DLL, switches UEDumper to the DLL provider, attaches to the reported process and imports its GNames, GObjects, GWorld, ProcessEvent and other offsets. No process ID is needed.",
		{ { "type", "object" }, { "properties", Json::object() } },
		[processProvider, sessionProvider](const Json&) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (!context.connectInjectedDll)
			return { "The desktop app cannot connect to an injected DLL in this session.", true };

		const auto connected = context.connectInjectedDll();

		if (!connected)
			return { connected.error(), true };

		const Process* process = processProvider();

		Json result = {
			{ "connected", true },
			{ "message", *connected },
			{ "provider", ProviderJson() },
		};

		if (process)
			result["process"] = ProcessJson(*process);

		return { JsonDump(result) };
	},
	});

	server.AddTool({
		"start_dump",
		"Starts a dump of the attached game in the background. If no project exists yet, creates one using the project argument or the game executable name. Use get_dump_status to follow it.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "project", { { "type", "string" }, { "description", "Project folder name to create when no project exists yet" } } },
					{ "ignore_problem", { { "type", "boolean" }, { "description", "Skip a failed engine check if the dump can continue anyway (default false)" } } },
				},
			},
		},
		[sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (!context.startDump)
			return { "The desktop app cannot start a dump in this session.", true };

		const auto started = context.startDump(arguments.value("ignore_problem", false), arguments.value("project", std::string()));

		if (!started)
			return { started.error(), true };

		return { JsonDump({ { "started", true }, { "message", *started } }) };
	},
	});

	server.AddTool({
		"cancel_dump",
		"Cancels the dump that is currently running. Cancellation is cooperative, so call get_dump_status until the dump stops.",
		{ { "type", "object" }, { "properties", Json::object() } },
		[sessionProvider](const Json&) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (!context.cancelDump || !context.cancelDump())
			return { "No dump is running.", true };

		return { JsonDump({ { "cancellationRequested", true }, { "message", "The dump will stop at the next safe point. Call get_dump_status to confirm." } }) };
	},
	});

	server.AddTool({
		"list_regions",
		"Lists committed memory regions in the attached process, optionally filtered by protection, readability, writability, executability or minimum size.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "protection", { { "type", "string" }, { "description", "Exact three-character protection such as r--, rw- or r-x" } } },
					{ "readable", { { "type", "boolean" }, { "description", "Only regions readable by the process" } } },
					{ "writable", { { "type", "boolean" }, { "description", "Only regions writable by the process" } } },
					{ "executable", { { "type", "boolean" }, { "description", "Only executable regions" } } },
					{ "min_size", { { "type", "integer" }, { "minimum", 0 }, { "description", "Minimum region size in bytes" } } },
					{ "limit", { { "type", "integer" }, { "minimum", 1 }, { "maximum", maximumRegionLimit }, { "description", "Maximum regions to return (default 500)" } } },
				},
			},
		},
		[processProvider](const Json& arguments) -> McpToolResult
	{
		const auto& process = RequireProcess(processProvider);
		const auto protection = arguments.value("protection", std::string());
		const bool filterReadable = arguments.value("readable", false);
		const bool filterWritable = arguments.value("writable", false);
		const bool filterExecutable = arguments.value("executable", false);
		const uint64_t minimumSize = arguments.contains("min_size") ? ParseUnsignedArgument(arguments.at("min_size"), "min_size") : 0;
		const int limit = arguments.value("limit", defaultRegionLimit);

		if (limit < 1 || limit > maximumRegionLimit)
			return { std::format("limit has to be between 1 and {}", maximumRegionLimit), true };

		auto regions = process.Regions();
		const auto providerStatus = MemoryProvider::ActiveStatus();

		if (providerStatus.configured && !providerStatus.connected)
			return { "The active memory provider isn't connected, so memory regions couldn't be listed.", true };

		if (providerStatus.configured && (providerStatus.capabilities & MemoryProviderProtocol::regionsCapability) == 0)
			return { "The active memory provider doesn't support listing memory regions.", true };

		std::ranges::sort(regions, {}, &MemoryRegion::baseAddress);

		Json selected = Json::array();
		size_t total = 0;

		for (const auto& region : regions)
		{
			if (!protection.empty() && !TextHelpers::EqualsIgnoreCase(region.protection, protection))
				continue;

			if ((filterReadable || filterWritable || filterExecutable) && region.protection.size() < 3)
				continue;

			if (filterReadable && region.protection[0] != 'r')
				continue;

			if (filterWritable && region.protection[1] != 'w')
				continue;

			if (filterExecutable && region.protection[2] != 'x')
				continue;

			if (region.size < minimumSize)
				continue;

			total++;

			if (selected.size() < static_cast<size_t>(limit))
			{
				selected.push_back({
					{ "base", std::format("0x{:X}", region.baseAddress) },
					{ "size", std::format("0x{:X}", region.size) },
					{ "protection", region.protection },
					{ "path", region.path },
				});
			}
		}

		const Json result = {
			{ "processId", process.Id() },
			{ "total", total },
			{ "returned", selected.size() },
			{ "truncated", selected.size() < total },
			{ "regions", std::move(selected) },
		};

		return { JsonDump(result) };
	},
	});

	server.AddTool({
		"write_memory",
		"Writes up to 4096 bytes to the attached process. Pass hex bytes or a value with type (bool, u8/u16/u32/u64, i8/i16/i32/i64, f32 or f64). Use dry_run to preview and verify false to skip the read-back check.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "address", { { "type", "string" }, { "description", "Start address, hex (0x...) or decimal" } } },
					{ "hex", { { "type", "string" }, { "description", "Bytes as hex, such as \"78 56 34 12\" or \"78563412\"" } } },
					{ "type", { { "type", "string" }, { "enum", Json::array({ "bool", "u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64", "f32", "f64" }) } } },
					{ "value", { { "description", "Value to write when type is used" } } },
					{ "dry_run", { { "type", "boolean" }, { "description", "Preview the read and encoded bytes without writing (default false)" } } },
					{ "verify", { { "type", "boolean" }, { "description", "Read the bytes back and compare them (default true)" } } },
				},
			},
			{ "required", Json::array({ "address" }) },
		},
		[processProvider, sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (context.busy)
			return { "A dump or export is running. Wait for it to finish before writing memory.", true };

		const auto& process = RequireProcess(processProvider);
		const uint64_t address = ParseAddress(arguments.at("address"));
		const bool hasHex = arguments.contains("hex");
		const bool hasValue = arguments.contains("value");
		const bool dryRun = arguments.value("dry_run", false);
		const bool verify = arguments.value("verify", true);

		if (hasHex && (hasValue || arguments.contains("type")))
			return { "Use either hex or value with type, not both.", true };

		if (!hasHex && (!hasValue || !arguments.contains("type")))
			return { "Pass hex, or pass both type and value.", true };

		std::expected<std::vector<uint8_t>, std::string> encoded;

		if (hasHex)
		{
			if (!arguments.at("hex").is_string())
				return { "hex has to be a string.", true };

			encoded = ParseHexBytes(arguments.at("hex").get_ref<const std::string&>());
		}
		else
		{
			if (!arguments.at("type").is_string())
				return { "type has to be a string.", true };

			encoded = EncodeValue(arguments.at("type").get<std::string>(), arguments.at("value"));
		}

		if (!encoded)
			return { encoded.error(), true };

		if (encoded->empty() || encoded->size() > maximumWriteSize)
			return { std::format("Write size has to be between 1 and {} bytes.", maximumWriteSize), true };

		std::vector<uint8_t> before(encoded->size());
		if (!process.Read(address, before.data(), before.size()))
			return { std::format("Couldn't read 0x{:X} before writing. Nothing was written.", address), true };

		Json result = {
			{ "address", std::format("0x{:X}", address) },
			{ "size", encoded->size() },
			{ "dryRun", dryRun },
			{ "written", false },
			{ "before", HexText(before) },
			{ "expected", HexText(*encoded) },
		};

		if (dryRun)
		{
			result["verified"] = false;
			result["wouldChange"] = before != *encoded;
			return { JsonDump(result) };
		}

		if (!process.Write(address, encoded->data(), encoded->size()))
			return { std::format("Couldn't write {} bytes to 0x{:X}. The provider may be read-only or the memory may not be writable.", encoded->size(), address), true };

		std::vector<uint8_t> after(encoded->size());
		const bool afterRead = process.Read(address, after.data(), after.size());

		result["written"] = true;
		result["after"] = HexText(after);
		result["afterComplete"] = afterRead;
		result["verified"] = verify && afterRead && after == *encoded;

		return { JsonDump(result), verify && !(afterRead && after == *encoded) };
	},
	});

	server.AddTool({
		"list_project_files",
		"Lists files and folders inside the current project folder, with optional subfolder, extension filter, recursive scan, offset and limit. Paths are always kept inside the project.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "path", { { "type", "string" }, { "description", "Relative subfolder inside the project" } } },
					{ "extension", { { "type", "string" }, { "description", "Only files with this extension, such as .json or .hpp" } } },
					{ "recursive", { { "type", "boolean" }, { "description", "Scan subfolders recursively (default true)" } } },
					{ "offset", { { "type", "integer" }, { "minimum", 0 }, { "description", "Number of matching entries to skip" } } },
					{ "limit", { { "type", "integer" }, { "minimum", 1 }, { "maximum", maximumFileLimit }, { "description", "Maximum entries to return (default 500)" } } },
				},
			},
		},
		[sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (context.busy)
			return { "UEDumper is busy with a dump or export. Try again when it finishes.", true };

		const auto relativePath = arguments.value("path", std::string());
		const auto resolved = ResolveProjectPath(context.projectDirectory, relativePath);

		if (!resolved)
			return { resolved.error(), true };

		std::error_code errorCode;
		if (!std::filesystem::is_directory(*resolved, errorCode) || errorCode)
			return { "The project path isn't a folder.", true };

		const auto extensionText = Trim(arguments.value("extension", std::string()));
		std::string extension = TextHelpers::Lowercase(extensionText);

		if (!extension.empty() && !extension.starts_with('.'))
			extension.insert(extension.begin(), '.');

		const bool recursive = arguments.value("recursive", true);
		const int64_t rawOffset = arguments.value("offset", int64_t{ 0 });
		const int limit = arguments.value("limit", defaultFileLimit);

		if (rawOffset < 0)
			return { "offset can't be negative.", true };

		if (limit < 1 || limit > maximumFileLimit)
			return { std::format("limit has to be between 1 and {}.", maximumFileLimit), true };

		const auto projectRoot = std::filesystem::weakly_canonical(context.projectDirectory, errorCode);
		if (errorCode)
			return { "Couldn't resolve the project folder: " + errorCode.message(), true };

		struct Entry
		{
			std::string path;
			uint64_t size = 0;
			bool directory = false;
		};

		std::vector<Entry> entries;
		size_t scannedEntries = 0;
		bool scanTruncated = false;
		const auto options = std::filesystem::directory_options::skip_permission_denied;

		const auto addEntry = [&](const std::filesystem::directory_entry& entry)
		{
			std::error_code entryError;
			const bool isDirectory = entry.is_directory(entryError);
			entryError.clear();
			const bool isRegular = !isDirectory && entry.is_regular_file(entryError);
			entryError.clear();
			const bool isSymlink = entry.is_symlink(entryError);
			entryError.clear();

			if (isSymlink)
			{
				std::error_code canonicalError;
				const auto target = std::filesystem::weakly_canonical(entry.path(), canonicalError);

				if (canonicalError || !IsWithinRoot(projectRoot, target))
					return;
			}

			if (!isDirectory && !isRegular)
				return;

			if (!extension.empty() && (!isRegular || !TextHelpers::EqualsIgnoreCase(PathText::ToUtf8(entry.path().extension()), extension)))
				return;

			uint64_t size = 0;

			if (isRegular)
			{
				size = static_cast<uint64_t>(entry.file_size(entryError));
				if (entryError)
					size = 0;

				entryError.clear();
			}

			const auto relative = entry.path().lexically_relative(projectRoot);
			entries.push_back({ PathText::ToUtf8(relative), size, isDirectory });
		};

		if (recursive)
		{
			std::filesystem::recursive_directory_iterator iterator(*resolved, options, errorCode);

			if (errorCode)
				return { "Couldn't scan the project folder: " + errorCode.message(), true };

			while (iterator != std::filesystem::recursive_directory_iterator())
			{
				if (scannedEntries >= maximumProjectScan)
				{
					scanTruncated = true;
					break;
				}

				scannedEntries++;
				addEntry(*iterator);
				iterator.increment(errorCode);

				if (errorCode)
				{
					errorCode.clear();
					break;
				}
			}
		}
		else
		{
			std::filesystem::directory_iterator iterator(*resolved, options, errorCode);

			if (errorCode)
				return { "Couldn't scan the project folder: " + errorCode.message(), true };

			while (iterator != std::filesystem::directory_iterator())
			{
				if (scannedEntries >= maximumProjectScan)
				{
					scanTruncated = true;
					break;
				}

				scannedEntries++;
				addEntry(*iterator);
				iterator.increment(errorCode);

				if (errorCode)
				{
					errorCode.clear();
					break;
				}
			}
		}

		std::ranges::sort(entries, [](const Entry& left, const Entry& right)
		{
#if UEDUMPER_WINDOWS
			return TextHelpers::Lowercase(left.path) < TextHelpers::Lowercase(right.path);
#else
			return left.path < right.path;
#endif
		});

		Json files = Json::array();
		const size_t offset = static_cast<size_t>(rawOffset);

		for (size_t index = offset; index < entries.size() && files.size() < static_cast<size_t>(limit); index++)
		{
			files.push_back({
				{ "path", entries[index].path },
				{ "size", entries[index].size },
				{ "directory", entries[index].directory },
			});
		}

		const bool hasMoreAfterPage = offset < entries.size() && files.size() < entries.size() - offset;
		const Json result = {
			{ "path", relativePath.empty() ? std::string(".") : relativePath },
			{ "total", entries.size() },
			{ "offset", offset },
			{ "returned", files.size() },
			{ "truncated", scanTruncated || hasMoreAfterPage },
			{ "scanTruncated", scanTruncated },
			{ "entries", std::move(files) },
		};

		return { JsonDump(result) };
	},
	});

	server.AddTool({
		"read_project_file",
		"Reads a file inside the current project folder in chunks. encoding can be auto (UTF-8 text or hex for binary), utf8 or hex. Use offset and max_bytes to continue reading.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "path", { { "type", "string" }, { "description", "Relative file path inside the project" } } },
					{ "offset", { { "type", "integer" }, { "minimum", 0 }, { "description", "Byte offset to start reading from (default 0)" } } },
					{ "max_bytes", { { "type", "integer" }, { "minimum", 1 }, { "maximum", maximumProjectReadSize }, { "description", "Maximum bytes to read (default 65536)" } } },
					{ "encoding", { { "type", "string" }, { "enum", Json::array({ "auto", "utf8", "hex" }) }, { "description", "Output encoding (default auto)" } } },
				},
			},
			{ "required", Json::array({ "path" }) },
		},
		[sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (context.busy)
			return { "UEDumper is busy with a dump or export. Try again when it finishes.", true };

		const auto relativePath = arguments.at("path").get<std::string>();
		const auto resolved = ResolveProjectPath(context.projectDirectory, relativePath);

		if (!resolved)
			return { resolved.error(), true };

		std::error_code errorCode;
		if (!std::filesystem::is_regular_file(*resolved, errorCode) || errorCode)
			return { "The project path isn't a file.", true };

		const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(*resolved, errorCode));
		if (errorCode)
			return { "Couldn't read the project file size: " + errorCode.message(), true };

		const int64_t offsetValue = arguments.value("offset", int64_t{ 0 });
		const int64_t maxBytesValue = arguments.value("max_bytes", defaultProjectReadSize);

		if (offsetValue < 0 || static_cast<uint64_t>(offsetValue) > fileSize)
			return { "offset is outside the file.", true };

		if (maxBytesValue < 1 || maxBytesValue > maximumProjectReadSize)
			return { std::format("max_bytes has to be between 1 and {}.", maximumProjectReadSize), true };

		const auto encoding = TextHelpers::Lowercase(arguments.value("encoding", std::string("auto")));
		if (encoding != "auto" && encoding != "utf8" && encoding != "hex")
			return { "encoding has to be auto, utf8 or hex.", true };

		const uint64_t offset = static_cast<uint64_t>(offsetValue);
		const size_t bytesToRead = static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(maxBytesValue), fileSize - offset));

		std::vector<uint8_t> bytes(bytesToRead);

		if (bytesToRead > 0)
		{
			std::ifstream file(*resolved, std::ios::binary);
			if (!file)
				return { "Couldn't open the project file.", true };

			file.seekg(static_cast<std::streamoff>(offset));
			file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

			if (!file && file.gcount() != static_cast<std::streamsize>(bytes.size()))
				return { "Couldn't read the requested project file range.", true };
		}

		const bool eof = offset + bytes.size() >= fileSize;
		const bool containsNull = std::find(bytes.begin(), bytes.end(), uint8_t{ 0 }) != bytes.end();
		const bool validUtf8 = IsValidUtf8(bytes, !eof);
		const bool textMode = encoding == "utf8" || (encoding == "auto" && !containsNull && validUtf8);
		const bool hexMode = !textMode;

		Json result = {
			{ "path", relativePath },
			{ "size", fileSize },
			{ "offset", offset },
			{ "bytesRead", bytes.size() },
			{ "nextOffset", offset + bytes.size() },
			{ "eof", eof },
			{ "encoding", hexMode ? "hex" : "utf8" },
		};

		if (hexMode)
			result["hex"] = HexText(bytes);
		else
		{
			result["text"] = bytes.empty() ? std::string() : std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
			result["validUtf8"] = validUtf8;
		}

		return { JsonDump(result) };
	},
	});
}
