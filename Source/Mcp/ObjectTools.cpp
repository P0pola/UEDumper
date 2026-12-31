#include "Mcp/McpTools.hpp"
#include "Mcp/McpValueTools.hpp"

#include "Core/Base/EngineName.hpp"
#include "Core/Base/TextHelpers.hpp"
#include "Core/Engine/Engine.hpp"
#include "Core/Live/Values.hpp"
#include "Core/Objects/UClass.hpp"
#include "Core/Objects/UObject.hpp"
#include "Core/System/MemoryProvider.hpp"
#include "Core/System/MemoryProviderProtocol.hpp"
#include "Script/GameTypes.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace
{
	using Json = nlohmann::json;
	using namespace McpValueTools;

	constexpr int maximumSuperDepth = 64;
	constexpr size_t maximumMemberWriteSize = 4096;

	const Reflection::Struct* FindStructByName(const Reflection::Database& database, const std::string& name)
	{
		if (const auto* structure = GameTypes::FindStruct(database, name))
			return structure;

		for (const auto& package : database.Packages())
		{
			for (const auto* structures : { &package.structs, &package.classes })
			{
				const auto found = std::ranges::find_if(*structures, [&name](const Reflection::Struct& structure) { return EngineName::Equals(structure.fullName, name); });

				if (found != structures->end())
					return &*found;
			}
		}

		return nullptr;
	}

	const Reflection::Struct* ObjectStruct(Engine& engine, const Reflection::Database& database, const uint64_t address)
	{
		UStruct currentClass = UObject(&engine, address).Class();

		for (int depth = 0; currentClass && depth < maximumSuperDepth; depth++)
		{
			const auto path = currentClass.PathName();

			for (const auto& package : database.Packages())
			{
				const auto found = std::ranges::find_if(package.classes, [&path](const Reflection::Struct& structure) { return EngineName::Equals(structure.fullName, path); });

				if (found != package.classes.end())
					return &*found;
			}

			currentClass = currentClass.Super();
		}

		return nullptr;
	}

	struct ResolvedField
	{
		Reflection::Member member;
		Live::FieldValue value;
	};

	std::expected<ResolvedField, std::string> ResolveMemberPath(const Live::ValueReader& reader, const uint64_t address, const Reflection::Struct* structure, const std::string_view path)
	{
		std::vector<std::string> segments;
		size_t start = 0;

		while (start <= path.size())
		{
			const auto end = path.find('.', start);
			const auto segment = path.substr(start, end == std::string_view::npos ? path.size() - start : end - start);

			if (segment.empty())
				return std::unexpected("member path contains an empty segment");

			segments.emplace_back(segment);

			if (end == std::string_view::npos)
				break;

			start = end + 1;
		}

		auto current = reader.ReadStruct(address, structure, Live::StructLayoutMode::ReflectedFields);
		if (!current)
			return std::unexpected("Couldn't read the object or struct from memory.");

		for (size_t segmentIndex = 0; segmentIndex < segments.size(); segmentIndex++)
		{
			const auto& segment = segments[segmentIndex];
			const auto fields = current.GetFields();
			size_t matchedIndex = fields.size();
			int matches = 0;

			for (size_t index = 0; index < fields.size(); index++)
			{
				if (!fields[index].missed && EngineName::Equals(fields[index].name, segment))
				{
					if (matches == 0)
						matchedIndex = index;

					matches++;
				}
			}

			if (matches == 0)
			{
				std::string available;

				for (const auto& field : fields)
				{
					if (field.missed)
						continue;

					if (!available.empty())
						available += ", ";

					available += field.name;

					if (available.size() > 300)
					{
						available += ", ...";
						break;
					}
				}

				return std::unexpected(std::format("No member named {} was found. Available members: {}", segment, available));
			}

			if (matches > 1)
				return std::unexpected(std::format("{} has {} members named {}", structure->cppName, matches, segment));

			auto field = current.GetAt(matchedIndex);
			if (!field)
				return std::unexpected(std::format("Member {} is outside the readable struct layout.", segment));

			if (segmentIndex + 1 == segments.size())
				return ResolvedField{ .member = *field.GetInfo(), .value = field };

			const auto& member = *field.GetInfo();

			if (member.isBit || !field.IsStruct() || member.arrayDim > 1)
				return std::unexpected(std::format("Member {} isn't a struct that can be followed further.", segment));

			current = field.AsStruct();
			if (!current)
				return std::unexpected(std::format("Couldn't read nested struct {}.", segment));
		}

		return std::unexpected("member path is empty");
	}

	std::expected<std::vector<uint8_t>, std::string> EncodeReflectedValue(const Live::ValueReader& reader, const Live::FieldValue& field, const Json& value)
	{
		const auto& member = *field.GetInfo();
		const int size = field.GetSize();

		if (size <= 0 || static_cast<size_t>(size) > maximumMemberWriteSize)
			return std::unexpected(std::format("The member size {} isn't supported for a value write.", size));

		if (member.arrayDim > 1)
			return std::unexpected("Fixed-size array members have to be written with hex, using the full member size.");

		if (member.isBit)
		{
			const auto parsed = ParseBoolean(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			auto bytes = field.GetBytes();
			uint8_t byte = bytes.empty() ? 0 : std::to_integer<uint8_t>(bytes.front());
			const uint8_t mask = static_cast<uint8_t>(1u << member.bitOffset);

			byte = *parsed ? static_cast<uint8_t>(byte | mask) : static_cast<uint8_t>(byte & ~mask);
			return std::vector<uint8_t>{ byte };
		}

		if (field.IsEnum())
		{
			if (size > 8)
				return std::unexpected("Enum members larger than eight bytes have to be written with hex.");

			const auto* enumInfo = reader.GetLayout().FindEnum(Live::EnumNameOf(member.type));
			const int bits = size * 8;
			const uint64_t mask = BitMask(bits);
			uint64_t raw = 0;

			if (value.is_string())
			{
				const auto text = Trim(value.get_ref<const std::string&>());

				if (enumInfo)
				{
					if (const auto enumValue = GameTypes::EnumValue(*enumInfo, text))
					{
						raw = static_cast<uint64_t>(*enumValue) & mask;
						return RawIntegerBytes(raw, static_cast<size_t>(size));
					}
				}
			}

			bool signedValue = false;

			if (value.is_number_integer() && !value.is_number_unsigned())
				signedValue = value.get<int64_t>() < 0;
			else if (value.is_string())
			{
				const auto text = Trim(value.get_ref<const std::string&>());
				signedValue = !text.empty() && text.front() == '-';
			}

			const auto parsed = ParseIntegerBits(value, bits, signedValue);
			if (!parsed)
				return std::unexpected(parsed.error());

			return RawIntegerBytes(*parsed, static_cast<size_t>(size));
		}

		switch (member.type.kind)
		{
		case PropertyKind::BoolProperty:
		{
			if (size != 1)
				return std::unexpected("Bool members have to be written with hex when their size isn't one byte.");

			const auto parsed = ParseBoolean(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			return std::vector<uint8_t>{ static_cast<uint8_t>(*parsed ? 1 : 0) };
		}

		case PropertyKind::ByteProperty:
		case PropertyKind::UInt16Property:
		case PropertyKind::UInt32Property:
		case PropertyKind::UInt64Property:
		{
			if (size > 8)
				return std::unexpected("Integer members larger than eight bytes have to be written with hex.");

			const auto parsed = ParseIntegerBits(value, size * 8, false);
			if (!parsed)
				return std::unexpected(parsed.error());

			return RawIntegerBytes(*parsed, static_cast<size_t>(size));
		}

		case PropertyKind::Int8Property:
		case PropertyKind::Int16Property:
		case PropertyKind::IntProperty:
		case PropertyKind::Int64Property:
		{
			if (size > 8)
				return std::unexpected("Integer members larger than eight bytes have to be written with hex.");

			const auto parsed = ParseIntegerBits(value, size * 8, true);
			if (!parsed)
				return std::unexpected(parsed.error());

			return RawIntegerBytes(*parsed, static_cast<size_t>(size));
		}

		case PropertyKind::FloatProperty:
		{
			if (size != 4)
				return std::unexpected("Float members have to be written with hex when their size isn't four bytes.");

			const auto parsed = ParseFloating(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			return NativeBytes(static_cast<float>(*parsed));
		}

		case PropertyKind::DoubleProperty:
		{
			if (size != 8)
				return std::unexpected("Double members have to be written with hex when their size isn't eight bytes.");

			const auto parsed = ParseFloating(value);
			if (!parsed)
				return std::unexpected(parsed.error());

			return NativeBytes(*parsed);
		}

		case PropertyKind::ObjectProperty:
		case PropertyKind::ClassProperty:
		case PropertyKind::InterfaceProperty:
		{
			if (size != 8)
				return std::unexpected("Pointer members have to be written with hex when their size isn't eight bytes.");

			if (value.is_null())
				return RawIntegerBytes(0, 8);

			try
			{
				return RawIntegerBytes(McpTools::ParseAddress(value), 8);
			}
			catch (const std::exception& exception)
			{
				return std::unexpected(exception.what());
			}
		}

		default: return std::unexpected(std::format("Reflected {} values aren't supported as a typed write. Pass hex bytes of length {} instead.", member.type.ToCpp(false), size));
		}
	}

	uint64_t ReadRawValue(const std::span<const uint8_t> bytes)
	{
		uint64_t value = 0;
		const size_t size = std::min(bytes.size(), sizeof(value));

		if (size > 0)
			std::memcpy(&value, bytes.data(), size);

		return value;
	}

	int64_t DecodeSigned(const uint64_t raw, const int bits)
	{
		if (bits >= 64)
			return static_cast<int64_t>(raw);

		const uint64_t mask = BitMask(bits);

		if (raw & (uint64_t{ 1 } << (bits - 1)))
			return static_cast<int64_t>(raw | ~mask);

		return static_cast<int64_t>(raw & mask);
	}

	Json DescribeFieldValue(const Reflection::Member& member, const std::span<const uint8_t> bytes, const Reflection::Enum* enumInfo)
	{
		Json result = {
			{ "hex", HexText(bytes) },
			{ "size", bytes.size() },
		};

		if (bytes.empty())
			return result;

		if (member.isBit)
		{
			result["value"] = (bytes.front() & (1u << member.bitOffset)) != 0;
			return result;
		}

		const uint64_t raw = ReadRawValue(bytes);
		const int bits = static_cast<int>(bytes.size() * 8);

		if (enumInfo)
		{
			const int64_t decoded = DecodeSigned(raw, bits);

			for (const auto& [name, value] : enumInfo->members)
			{
				if (value == decoded)
				{
					result["value"] = name;
					return result;
				}
			}

			result["value"] = decoded;
			return result;
		}

		switch (member.type.kind)
		{
		case PropertyKind::BoolProperty: result["value"] = bytes.front() != 0; break;
		case PropertyKind::ByteProperty: result["value"] = raw & 0xFF; break;
		case PropertyKind::Int8Property:
		case PropertyKind::Int16Property:
		case PropertyKind::IntProperty:
		case PropertyKind::Int64Property: result["value"] = DecodeSigned(raw, bits); break;
		case PropertyKind::UInt16Property:
		case PropertyKind::UInt32Property:
		case PropertyKind::UInt64Property: result["value"] = raw; break;
		case PropertyKind::FloatProperty:
		{
			if (bytes.size() == 4)
			{
				float value = 0;
				std::memcpy(&value, bytes.data(), sizeof(value));

				if (std::isfinite(value))
					result["value"] = value;
				else
					result["value"] = std::isnan(value) ? "NaN" : (value < 0 ? "-Infinity" : "Infinity");
			}

			break;
		}
		case PropertyKind::DoubleProperty:
		{
			if (bytes.size() == 8)
			{
				double value = 0;
				std::memcpy(&value, bytes.data(), sizeof(value));

				if (std::isfinite(value))
					result["value"] = value;
				else
					result["value"] = std::isnan(value) ? "NaN" : (value < 0 ? "-Infinity" : "Infinity");
			}

			break;
		}
		case PropertyKind::ObjectProperty:
		case PropertyKind::ClassProperty:
		case PropertyKind::InterfaceProperty: result["value"] = std::format("0x{:X}", raw); break;
		default: break;
		}

		return result;
	}
}

void McpTools::RegisterObjectTools(McpServer& server, ScriptEngine::ProcessProvider, SessionProvider sessionProvider)
{
	server.AddTool({
		"write_object_member",
		"Writes one reflected member of a live object or struct. member can follow nested structs with dots, such as RootComponent.RelativeLocation.X. Pass value for typed writes (bool, integers, enums, floats, object pointers) or hex for exact raw bytes. Call get_type or inspect_object first to see the member path and size.",
		{
			{ "type", "object" },
			{
				"properties",
				{
					{ "address", { { "type", "string" }, { "description", "Address of the object or struct" } } },
					{ "type", { { "type", "string" }, { "description", "Optional class or struct name. When omitted, the object's UClass is used" } } },
					{ "member", { { "type", "string" }, { "description", "Reflected member path, such as RelativeLocation.X" } } },
					{ "value", { { "description", "Typed value to write" } } },
					{ "hex", { { "type", "string" }, { "description", "Exact raw bytes for the member, such as \"00 00 80 3F\"" } } },
					{ "dry_run", { { "type", "boolean" }, { "description", "Read and encode without writing (default false)" } } },
					{ "verify", { { "type", "boolean" }, { "description", "Read back and compare the member after writing (default true)" } } },
				},
			},
			{ "required", Json::array({ "address", "member" }) },
		},
		[sessionProvider](const Json& arguments) -> McpToolResult
	{
		const auto context = sessionProvider();

		if (context.busy)
			return { "A dump or export is running. Wait for it to finish before writing reflected members.", true };

		if (!context.engine || !context.database)
			return { "No live engine or dump is available. Attach the game and finish a dump first.", true };

		Engine& engine = *context.engine;
		const Reflection::Database& database = *context.database;
		const uint64_t address = ParseAddress(arguments.at("address"));
		const std::string memberPath = arguments.at("member").get<std::string>();
		const bool dryRun = arguments.value("dry_run", false);
		const bool verify = arguments.value("verify", true);
		const bool hasHex = arguments.contains("hex");
		const bool hasValue = arguments.contains("value");

		if (memberPath.empty())
			return { "member can't be empty.", true };

		if (hasHex == hasValue)
			return { "Pass exactly one of value and hex.", true };

		std::string typeName;

		if (arguments.contains("type") && !arguments.at("type").is_null())
		{
			if (!arguments.at("type").is_string())
				return { "type has to be a string.", true };

			typeName = arguments.at("type").get<std::string>();
		}

		const Reflection::Struct* structure = nullptr;

		if (!typeName.empty())
		{
			structure = FindStructByName(database, typeName);

			if (!structure)
				return { "No class or struct named " + typeName + " is in the dump.", true };
		}
		else
		{
			structure = ObjectStruct(engine, database, address);

			if (!structure)
				return { "Couldn't determine the object's class. Pass type with a class or struct name from get_type.", true };
		}

		const Live::ValueReader reader(engine, database);
		const auto resolved = ResolveMemberPath(reader, address, structure, memberPath);

		if (!resolved)
			return { resolved.error(), true };

		const auto& field = resolved->value;
		const auto& member = resolved->member;
		const uint64_t memberAddress = field.GetAddress();
		const int memberSize = field.GetSize();

		if (memberSize <= 0 || static_cast<size_t>(memberSize) > maximumMemberWriteSize)
			return { std::format("This member is {} bytes; value writes support 1 to {} bytes. Use write_memory for larger ranges.", memberSize, maximumMemberWriteSize), true };

		std::expected<std::vector<uint8_t>, std::string> encoded;

		if (hasHex)
		{
			if (!arguments.at("hex").is_string())
				return { "hex has to be a string.", true };

			encoded = ParseHexBytes(arguments.at("hex").get_ref<const std::string&>());
		}
		else
			encoded = EncodeReflectedValue(reader, field, arguments.at("value"));

		if (!encoded)
			return { encoded.error(), true };

		if (encoded->size() != static_cast<size_t>(memberSize))
		{
			if (hasHex)
				return { std::format("hex has {} bytes, but {} needs exactly {} bytes.", encoded->size(), memberPath, memberSize), true };

			return { std::format("The encoded value has {} bytes, but {} needs {} bytes.", encoded->size(), memberPath, memberSize), true };
		}

		std::vector<uint8_t> before(static_cast<size_t>(memberSize));
		if (!engine.GetProcess().Read(memberAddress, before.data(), before.size()))
			return { std::format("Couldn't read {} at 0x{:X}. Nothing was written.", memberPath, memberAddress), true };

		const Reflection::Enum* enumInfo = field.IsEnum() ? reader.GetLayout().FindEnum(Live::EnumNameOf(member.type)) : nullptr;
		const auto describe = [&](const std::vector<uint8_t>& bytes) { return DescribeFieldValue(member, std::span<const uint8_t>(bytes.data(), bytes.size()), enumInfo); };

		Json result = {
			{ "address", std::format("0x{:X}", address) },
			{ "type", structure->cppName },
			{ "member", memberPath },
			{ "fieldType", member.type.ToCpp(false) },
			{ "memberAddress", std::format("0x{:X}", memberAddress) },
			{ "size", encoded->size() },
			{ "dryRun", dryRun },
			{ "written", false },
			{ "verified", false },
			{ "before", describe(before) },
			{ "expected", describe(*encoded) },
		};

		if (dryRun)
		{
			result["wouldChange"] = before != *encoded;
			return { result.dump(2, ' ', false, Json::error_handler_t::replace) };
		}

		const auto providerStatus = MemoryProvider::ActiveStatus();
		if (providerStatus.configured && providerStatus.connected && (providerStatus.capabilities & MemoryProviderProtocol::writeCapability) == 0)
			return { "The active memory provider doesn't support writing.", true };

		if (!engine.GetProcess().Write(memberAddress, encoded->data(), encoded->size()))
			return { std::format("Couldn't write {} at 0x{:X}. The memory may be read-only or the provider may not support writing.", memberPath, memberAddress), true };

		std::vector<uint8_t> after(static_cast<size_t>(memberSize));
		const bool afterRead = engine.GetProcess().Read(memberAddress, after.data(), after.size());

		result["written"] = true;
		result["after"] = afterRead ? describe(after) : Json(nullptr);
		result["afterComplete"] = afterRead;
		result["verified"] = verify && afterRead && after == *encoded;

		const bool failedVerification = verify && !(afterRead && after == *encoded);
		return { result.dump(2, ' ', false, Json::error_handler_t::replace), failedVerification };
	},
	});
}
