#include "Mcp/McpTools.hpp"

#include "Core/Base/Logger.hpp"
#include "Core/Base/TextHelpers.hpp"
#include "Core/Engine/Engine.hpp"
#include "Script/Export/CppExporter.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <stdexcept>

namespace
{
	using Json = nlohmann::json;

	constexpr size_t maximumReadSize = 4096;
	constexpr size_t bytesPerDumpLine = 16;
	constexpr int defaultLogCount = 50;
	constexpr int maximumLogCount = 500;

	Json ModuleJson(const Module& module)
	{
		return {
			{ "name", module.name },
			{ "path", module.path },
			{ "base", std::format("0x{:X}", module.baseAddress) },
			{ "size", std::format("0x{:X}", module.size) },
		};
	}

	std::string HexDump(const uint64_t address, const std::vector<uint8_t>& bytes)
	{
		std::string dump;

		for (size_t lineStart = 0; lineStart < bytes.size(); lineStart += bytesPerDumpLine)
		{
			const size_t lineEnd = std::min(lineStart + bytesPerDumpLine, bytes.size());

			std::string hexColumn;
			std::string textColumn;

			for (size_t index = lineStart; index < lineEnd; index++)
			{
				hexColumn += std::format("{:02X} ", bytes[index]);
				textColumn += std::isprint(bytes[index]) ? static_cast<char>(bytes[index]) : '.';
			}

			dump += std::format("{:016X}  {:<48} {}\n", address + lineStart, hexColumn, textColumn);
		}

		return dump;
	}
}

const Process& McpTools::RequireProcess(const ScriptEngine::ProcessProvider& processProvider)
{
	const Process* process = processProvider();

	if (!process)
		throw std::runtime_error("No process is attached. Attach to the game on UEDumper's start screen first.");

	return *process;
}

uint64_t McpTools::ParseAddress(const nlohmann::json& value)
{
	if (value.is_number_unsigned())
		return value.get<uint64_t>();

	if (!value.is_string())
		throw std::runtime_error("address has to be a string such as \"0x7FF6A1B20000\"");

	std::string text = value.get<std::string>();
	int base = 10;

	if (text.starts_with("0x") || text.starts_with("0X"))
	{
		text.erase(0, 2);
		base = 16;
	}

	uint64_t address = 0;
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), address, base);

	if (error != std::errc() || end != text.data() + text.size())
		throw std::runtime_error("address \"" + value.get<std::string>() + "\" isn't a hex or decimal number");

	return address;
}

const Reflection::Database& McpTools::RequireDatabase(const SessionContext& context)
{
	if (context.busy)
		throw std::runtime_error("UEDumper is busy with a dump or an export. Try again when it finishes.");

	if (!context.database)
		throw std::runtime_error("There is no dump yet. Dump the game or open a project in UEDumper first.");

	return *context.database;
}

void McpTools::Register(McpServer& server, ScriptEngine& scriptEngine, ScriptEngine::ProcessProvider processProvider, SessionProvider sessionProvider)
{
	server.AddTool({
		"get_process",
		"Shows the process UEDumper is attached to: name, PID and the main module's base address and size.",
		{ { "type", "object" }, { "properties", Json::object() } },
		[processProvider](const Json&) -> McpToolResult
	{
		const Process* process = processProvider();

		if (!process)
			return { R"({"attached": false})" };

		const Json result = {
			{ "attached", true },
			{ "processId", process->Id() },
			{ "name", process->Name() },
			{ "mainModule", ModuleJson(process->MainModule()) },
		};

		return { result.dump(2) };
	},
	});

	server.AddTool({
		"list_modules",
		"Lists the modules loaded in the attached process, optionally only those whose name contains a filter.",
		{
			{ "type", "object" },
			{ "properties", { { "filter", { { "type", "string" }, { "description", "Case-insensitive part of the module name" } } } } },
		},
		[processProvider](const Json& arguments) -> McpToolResult
	{
		const auto& process = RequireProcess(processProvider);

		const auto filter = arguments.value("filter", std::string());

		Json modules = Json::array();

		for (const auto& module : process.Modules())
		{
			if (filter.empty() || TextHelpers::ContainsIgnoreCase(module.name, filter))
				modules.push_back(ModuleJson(module));
		}

		return { modules.dump(2) };
	},
	});

	server.AddTool({
		"read_memory",
		"Reads up to 4096 bytes from the attached process. format hex returns the classic hex dump; bytes returns a JSON byte array; u8/u16/u32/u64 and i8/i16/i32/i64 return little-endian integer arrays; f32/f64 return floats; string and utf16 return decoded text. Unreadable pages read as zeros.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "address", { { "type", "string" }, { "description", "Start address, hex (0x...) or decimal" } } },
					{ "size", { { "type", "integer" }, { "minimum", 1 }, { "maximum", maximumReadSize } } },
					{ "format", { { "type", "string" }, { "enum", Json::array({ "hex", "bytes", "u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64", "f32", "f64", "string", "utf16" }) }, { "description", "Output format (default hex)" } } },
				},
			},
			{ "required", Json::array({ "address", "size" }) },
		},
		[processProvider](const Json& arguments) -> McpToolResult
	{
		const auto& process = RequireProcess(processProvider);

		const uint64_t address = ParseAddress(arguments.at("address"));
		const auto size = arguments.at("size").get<size_t>();
		const auto format = TextHelpers::Lowercase(arguments.value("format", std::string("hex")));

		if (size == 0 || size > maximumReadSize)
			return { std::format("size has to be between 1 and {}", maximumReadSize), true };

		std::vector<uint8_t> bytes(size);
		const bool complete = process.Read(address, bytes.data(), bytes.size());

		if (format == "hex")
		{
			auto dump = HexDump(address, bytes);

			if (!complete)
				dump += "Part of the range couldn't be read and is shown as zeros.\n";

			return { dump };
		}

		Json result = {
			{ "address", std::format("0x{:X}", address) },
			{ "size", size },
			{ "format", format },
			{ "complete", complete },
		};

		const auto dumpJson = [](const Json& value) { return value.dump(2, ' ', false, Json::error_handler_t::replace); };

		if (format == "bytes")
		{
			result["bytes"] = bytes;
			return { dumpJson(result) };
		}

		if (format == "string")
		{
			const auto terminator = std::find(bytes.begin(), bytes.end(), uint8_t{ 0 });
			result["text"] = std::string(reinterpret_cast<const char*>(bytes.data()), static_cast<size_t>(terminator - bytes.begin()));
			return { dumpJson(result) };
		}

		if (format == "utf16")
		{
			if (size % sizeof(char16_t) != 0)
				return { "size has to be a multiple of 2 for format utf16", true };

			std::u16string text(size / sizeof(char16_t), u'\0');
			std::memcpy(text.data(), bytes.data(), size);

			const auto terminator = std::find(text.begin(), text.end(), u'\0');
			text.erase(terminator, text.end());
			result["text"] = TextHelpers::Utf16ToUtf8(text);
			return { dumpJson(result) };
		}

		size_t width = 0;

		if (format == "u8" || format == "i8")
			width = 1;
		else if (format == "u16" || format == "i16")
			width = 2;
		else if (format == "u32" || format == "i32" || format == "f32")
			width = 4;
		else if (format == "u64" || format == "i64" || format == "f64")
			width = 8;

		if (width == 0)
			return { "format has to be hex, bytes, u8, u16, u32, u64, i8, i16, i32, i64, f32, f64, string or utf16", true };

		if (size % width != 0)
			return { std::format("size has to be a multiple of {} for format {}", width, format), true };

		Json values = Json::array();
		const auto pushFloat = [&values](const double value)
		{
			if (std::isnan(value))
				values.push_back("NaN");
			else if (std::isinf(value))
				values.push_back(value < 0 ? "-Infinity" : "Infinity");
			else
				values.push_back(value);
		};

		for (size_t offset = 0; offset < bytes.size(); offset += width)
		{
			const uint8_t* source = bytes.data() + offset;

			if (format == "u8")
				values.push_back(*source);
			else if (format == "i8")
			{
				int8_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "u16")
			{
				uint16_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "i16")
			{
				int16_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "u32")
			{
				uint32_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "i32")
			{
				int32_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "u64")
			{
				uint64_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "i64")
			{
				int64_t value = 0;
				std::memcpy(&value, source, sizeof(value));
				values.push_back(value);
			}
			else if (format == "f32")
			{
				float value = 0;
				std::memcpy(&value, source, sizeof(value));
				pushFloat(value);
			}
			else if (format == "f64")
			{
				double value = 0;
				std::memcpy(&value, source, sizeof(value));
				pushFloat(value);
			}
		}

		result["values"] = std::move(values);
		return { dumpJson(result) };
	},
	});

	server.AddTool({
		"run_lua",
		"Runs Lua inside UEDumper against the attached process and returns what it printed and returned. "
		"Globals persist between calls. API: Process.Base(), Process.MainModule(), Process.Modules(), "
		"Process.FindModule(name), Process.ReadU8/U16/U32/U64/I8/I16/I32/I64/Float/Double/Pointer(address), "
		"matching Write functions, Process.ReadBytes(address, count), Process.ReadString(address, maxLength), "
		"Process.ReadWideString(address, maxLength), Process.WriteBytes(address, bytes), Hex(value, width), "
		"Sleep(milliseconds), Log(...), print(...). After a dump, game objects are typed by the dump: GetWorld(), "
		"FindObject(path, className), object.Member reads and writes reflected members by their C++ name, "
		"object:GetName(), object:GetPathName(), object:IsA(className), object:Cast(className) (nil if it isn't one), "
		"object:As(className), object:Address(), #array, array[i] (1-based), ipairs(array), EnumName.Value. "
		"Scripts that only use this API and local variables can be exported to C++ with export_lua. "
		"Scripts are stopped after 5 seconds.",
		{
			{ "type", "object" },
			{ "properties", { { "code", { { "type", "string" }, { "description", "Lua source to run" } } } } },
			{ "required", Json::array({ "code" }) },
		},
		[&scriptEngine](const Json& arguments) -> McpToolResult
	{
		const auto result = scriptEngine.Run(arguments.at("code").get<std::string>(), "run_lua");

		std::string text = result.output;

		if (!result.returnValue.empty())
			text += "Returned: " + result.returnValue + "\n";

		if (!result.succeeded)
			text += "Error: " + result.error + "\n";

		if (text.empty())
			text = "The script finished without output.";

		return { text, !result.succeeded };
	},
	});

	server.AddTool({
		"export_lua",
		"Translates a Lua script that uses the game object API (see run_lua) into C++ for the generated MDK "
		"(external, reads memory) and the internal SDK (DLL). Writes Scripts/<name>.hpp and Scripts/ScriptRuntime.hpp "
		"into the project's MDK and InternalSDK folders; the C++ entry point is Scripts::<name>::Run(std::ostream&). "
		"Only local variables, top level functions with ---@param/---@return annotations, if/while/numeric for/ipairs loops, "
		"print and the game API are supported; anything else is reported with its line. With write false the C++ is returned instead.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "code", { { "type", "string" }, { "description", "Lua source to export" } } },
					{ "name", { { "type", "string" }, { "description", "Script name, used for the file and the C++ namespace" } } },
					{ "mdk", { { "type", "boolean" }, { "description", "Export for the MDK (default true)" } } },
					{ "internal_sdk", { { "type", "boolean" }, { "description", "Export for the internal SDK (default true)" } } },
					{ "write", { { "type", "boolean" }, { "description", "Write the files (default true) or return the C++" } } },
				},
			},
			{ "required", Json::array({ "code", "name" }) },
		},
		[sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();
		const auto& database = RequireDatabase(context);

		const auto code = arguments.at("code").get<std::string>();
		const auto scriptName = CppExporter::ScriptName(arguments.at("name").get<std::string>());
		const bool exportMdk = arguments.value("mdk", true);
		const bool exportSdk = arguments.value("internal_sdk", true);

		if (!exportMdk && !exportSdk)
			return { "Pick at least one of mdk and internal_sdk.", true };

		if (!arguments.value("write", true))
		{
			std::string text;

			for (const auto target : { CppExporter::Target::Mdk, CppExporter::Target::Sdk })
			{
				if ((target == CppExporter::Target::Mdk && !exportMdk) || (target == CppExporter::Target::Sdk && !exportSdk))
					continue;

				const auto header = CppExporter::Export(code, database, target, scriptName);
				const auto* targetName = target == CppExporter::Target::Mdk ? "MDK" : "Internal SDK";

				if (!header)
					return { std::format("{}:\n{}", targetName, header.error()), true };

				text += std::format("// {}: Scripts/{}.hpp\n{}\n", targetName, scriptName, *header);
			}

			return { text };
		}

		const Process* process = context.engine ? &context.engine->GetProcess() : nullptr;
		const auto gWorldRva = Engine::ResolveRva(*context.config, process, "GWorld");
		const auto* gWorldOffset = context.config->FindOffset("GWorld");
		const auto written = CppExporter::Write(code, database, context.projectDirectory, { scriptName, gWorldRva, gWorldOffset ? gWorldOffset->module : std::string(), exportMdk, exportSdk });

		if (!written)
			return { written.error(), true };

		std::string text = "Wrote:\n";

		for (const auto& path : *written)
			text += path.string() + "\n";

		return { text };
	},
	});

	server.AddTool({
		"get_log",
		"Returns the newest entries of UEDumper's log.",
		{
			{ "type", "object" },
			{ "properties", { { "count", { { "type", "integer" }, { "minimum", 1 }, { "maximum", maximumLogCount } } } } },
		},
		[](const Json& arguments) -> McpToolResult
	{
		const int count = std::clamp(arguments.value("count", defaultLogCount), 1, maximumLogCount);
		const int entryCount = Logger::GetEntryCount();

		std::string text;

		for (const auto& entry : Logger::GetEntries(std::max(0, entryCount - count), count))
			text += std::format("{} [{}] {} {}: {}\n", entry.index, entry.time, Logger::LevelName(entry.level), entry.origin, entry.message);

		return { text.empty() ? "The log is empty." : text };
	},
	});

	RegisterRepairTools(server, processProvider, sessionProvider);
	RegisterCodeTools(server, processProvider, sessionProvider);
	RegisterRuntimeTools(server, processProvider, sessionProvider);
	RegisterObjectTools(server, processProvider, sessionProvider);
	RegisterDumpTools(server, std::move(processProvider), std::move(sessionProvider));
}
