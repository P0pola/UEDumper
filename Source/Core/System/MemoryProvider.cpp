#include "Core/System/MemoryProvider.hpp"

#include "Core/Base/Logger.hpp"
#include "Core/Base/Platform.hpp"
#include "Core/Base/TextHelpers.hpp"
#include "Core/System/MemoryProviderProtocol.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <span>
#include <string_view>

#if UEDUMPER_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace
{
	using namespace MemoryProviderProtocol;

	constexpr uint64_t pageSize = 0x1000;
	constexpr uint64_t pageMask = ~(pageSize - 1);
	constexpr size_t maximumCachedPages = 32768;
	constexpr uint64_t readAheadSize = 0x10000;
	constexpr size_t uncachedReadSize = 0x10000;
	constexpr size_t pagesPerBatch = 1024;
	constexpr auto pageLifetime = std::chrono::milliseconds(100);
	constexpr auto prefetchedPageLifetime = std::chrono::seconds(2);

#if UEDUMPER_WINDOWS
	constexpr int sendFlags = 0;
#else
	constexpr int sendFlags = MSG_NOSIGNAL;
#endif

	std::mutex activeMutex;
	std::shared_ptr<MemoryProvider> activeProvider;

	class ByteWriter
	{
	public:
		template <typename T>
		void Put(const T value)
		{
			const auto* valueBytes = reinterpret_cast<const std::byte*>(&value);
			bytes.insert(bytes.end(), valueBytes, valueBytes + sizeof(T));
		}

		std::vector<std::byte> bytes;
	};

	class ByteReader
	{
	public:
		explicit ByteReader(const std::span<const std::byte> source) : source(source) {}

		template <typename T>
		T Get()
		{
			T value{};

			if (offset + sizeof(T) > source.size())
			{
				failed = true;
				return value;
			}

			std::memcpy(&value, source.data() + offset, sizeof(T));
			offset += sizeof(T);

			return value;
		}

		std::string String()
		{
			const auto length = Get<uint16_t>();

			if (failed || offset + length > source.size())
			{
				failed = true;
				return {};
			}

			std::string text(reinterpret_cast<const char*>(source.data() + offset), length);
			offset += length;

			return text;
		}

		std::span<const std::byte> Bytes(const size_t size)
		{
			if (offset + size > source.size())
			{
				failed = true;
				return {};
			}

			const auto bytes = source.subspan(offset, size);
			offset += size;

			return bytes;
		}

		[[nodiscard]] bool Failed() const { return failed; }

	private:
		std::span<const std::byte> source;
		size_t offset = 0;
		bool failed = false;
	};

	bool SendAll(const intptr_t handle, const std::byte* bytes, size_t size, const bool namedPipe)
	{
		while (size > 0)
		{
			const auto chunk = static_cast<size_t>(std::min<size_t>(size, 0x100000));

#if UEDUMPER_WINDOWS
			if (namedPipe)
			{
				DWORD written = 0;

				if (!WriteFile(reinterpret_cast<HANDLE>(handle), bytes, static_cast<DWORD>(chunk), &written, nullptr) || written == 0)
					return false;

				bytes += written;
				size -= written;
				continue;
			}
#else
			(void)namedPipe;
#endif

			const auto sent = send(static_cast<decltype(socket(0, 0, 0))>(handle), reinterpret_cast<const char*>(bytes), static_cast<int>(chunk), sendFlags);

			if (sent <= 0)
				return false;

			bytes += sent;
			size -= static_cast<size_t>(sent);
		}

		return true;
	}

	bool ReceiveAll(const intptr_t handle, std::byte* bytes, size_t size, const bool namedPipe)
	{
		while (size > 0)
		{
			const auto chunk = static_cast<size_t>(std::min<size_t>(size, 0x100000));

#if UEDUMPER_WINDOWS
			if (namedPipe)
			{
				DWORD received = 0;

				if (!ReadFile(reinterpret_cast<HANDLE>(handle), bytes, static_cast<DWORD>(chunk), &received, nullptr) || received == 0)
					return false;

				bytes += received;
				size -= received;
				continue;
			}
#else
			(void)namedPipe;
#endif

			const auto received = recv(static_cast<decltype(socket(0, 0, 0))>(handle), reinterpret_cast<char*>(bytes), static_cast<int>(chunk), 0);

			if (received <= 0)
				return false;

			bytes += received;
			size -= static_cast<size_t>(received);
		}

		return true;
	}

	void CloseConnectionHandle(const intptr_t handle, const bool namedPipe)
	{
#if UEDUMPER_WINDOWS
		if (namedPipe)
			CloseHandle(reinterpret_cast<HANDLE>(handle));
		else
			closesocket(static_cast<SOCKET>(handle));
#else
		(void)namedPipe;
		close(static_cast<int>(handle));
#endif
	}

	std::string EndpointName(const bool injectedDll, const std::string& host, const uint16_t port)
	{
		return injectedDll ? std::string("the injected UEMenu DLL") : "the memory provider at " + host + ':' + std::to_string(port);
	}

#if UEDUMPER_WINDOWS
	std::wstring FindInjectedDllPipe()
	{
		WIN32_FIND_DATAW entry{};
		const HANDLE search = FindFirstFileW(injectedDllPipeSearch, &entry);

		if (search == INVALID_HANDLE_VALUE)
			return {};

		std::wstring selectedName;
		uint32_t selectedProcessId = 0;

		do
		{
			const std::wstring_view name(entry.cFileName);
			const auto separator = name.find(L'-');

			if (separator == std::wstring_view::npos || separator + 1 >= name.size())
				continue;

			uint64_t processId = 0;
			bool validProcessId = true;

			for (const wchar_t character : name.substr(separator + 1))
			{
				if (character < L'0' || character > L'9')
				{
					validProcessId = false;
					break;
				}

				processId = processId * 10 + static_cast<uint64_t>(character - L'0');

				if (processId > UINT32_MAX)
				{
					validProcessId = false;
					break;
				}
			}

			if (validProcessId && processId > selectedProcessId)
			{
				selectedProcessId = static_cast<uint32_t>(processId);
				selectedName.assign(name.data(), name.size());
			}
		} while (FindNextFileW(search, &entry));

		FindClose(search);

		if (selectedName.empty())
			return {};

		return std::wstring(injectedDllPipeRoot) + selectedName;
	}
#endif

	bool StartSockets()
	{
#if UEDUMPER_WINDOWS
		static const bool started = []
		{
			WSADATA socketData{};
			return WSAStartup(MAKEWORD(2, 2), &socketData) == 0;
		}();

		return started;
#else
		return true;
#endif
	}

	AttachError AttachErrorFor(const uint8_t status)
	{
		switch (status)
		{
		case notFoundStatus: return AttachError::NotFound;
		case accessDeniedStatus: return AttachError::AccessDenied;
		case noMainModuleStatus: return AttachError::NoMainModule;
		default: return AttachError::NotFound;
		}
	}

	const char* OpcodeName(const uint8_t opcode)
	{
		switch (opcode)
		{
		case helloOpcode: return "Hello";
		case listProcessesOpcode: return "List processes";
		case attachOpcode: return "Attach";
		case modulesOpcode: return "Modules";
		case regionsOpcode: return "Regions";
		case readOpcode: return "Read";
		case writeOpcode: return "Write";
		case findOffsetsOpcode: return "Find offsets";
		default: return "an unknown request";
		}
	}
}

bool MemoryProvider::Configure(const std::string& endpoint)
{
	std::lock_guard lock(activeMutex);

	if (endpoint.empty())
	{
		activeProvider.reset();
		return true;
	}

	if (TextHelpers::EqualsIgnoreCase(endpoint, "dll"))
	{
		activeProvider = std::make_shared<MemoryProvider>(true);

		Logger::Log(LogLevel::Info, "MEMORY", "Using the injected UEMenu DLL as the memory provider");
		return true;
	}

	const auto separator = endpoint.rfind(':');
	const std::string host = separator == std::string::npos ? std::string("127.0.0.1") : endpoint.substr(0, separator);
	const std::string portText = separator == std::string::npos ? endpoint : endpoint.substr(separator + 1);

	uint16_t port = 0;
	const auto [end, error] = std::from_chars(portText.data(), portText.data() + portText.size(), port);

	if (host.empty() || error != std::errc() || end != portText.data() + portText.size() || port == 0)
	{
		Logger::Log(LogLevel::Error, "MEMORY", "\"%s\" isn't a memory provider address, use dll or host:port such as 127.0.0.1:7878", endpoint.c_str());
		activeProvider.reset();
		return false;
	}

	activeProvider = std::make_shared<MemoryProvider>(host, port);

	Logger::Log(LogLevel::Info, "MEMORY", "Using the memory provider at %s:%u", host.c_str(), port);
	return true;
}

std::shared_ptr<MemoryProvider> MemoryProvider::Active()
{
	std::lock_guard lock(activeMutex);

	return activeProvider;
}

MemoryProviderStatus MemoryProvider::ActiveStatus()
{
	std::shared_ptr<MemoryProvider> provider;

	{
		std::lock_guard lock(activeMutex);
		provider = activeProvider;
	}

	if (!provider)
		return {};

	std::lock_guard lock(provider->mutex);

	return {
		.configured = true,
		.injectedDll = provider->injectedDll,
		.endpoint = provider->injectedDll ? std::string("dll") : provider->host + ':' + std::to_string(provider->port),
		.connected = provider->socketHandle >= 0,
		.capabilities = provider->capabilities,
		.attachedProcessId = provider->attachedProcessId,
	};
}

bool MemoryProvider::IsInjectedDllMode()
{
	std::lock_guard lock(activeMutex);

	return activeProvider && activeProvider->injectedDll;
}

MemoryProvider::MemoryProvider(std::string host, const uint16_t port) : host(std::move(host)), port(port) {}

MemoryProvider::MemoryProvider(const bool injectedDll) : injectedDll(injectedDll) {}

MemoryProvider::~MemoryProvider()
{
	Disconnect();
}

bool MemoryProvider::Connect()
{
	if (socketHandle >= 0)
		return true;

	if (injectedDll)
	{
		if (!ConnectInjectedDll())
			return false;
	}
	else
	{
		if (!StartSockets())
			return false;

		addrinfo hints{};
		hints.ai_family = AF_UNSPEC;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_protocol = IPPROTO_TCP;

		addrinfo* addresses = nullptr;
		const auto portText = std::to_string(port);

		if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &addresses) != 0 || !addresses)
		{
			if (!reportedFailure)
				Logger::Log(LogLevel::Error, "MEMORY", "Couldn't resolve the memory provider host %s", host.c_str());

			reportedFailure = true;
			return false;
		}

		for (const auto* address = addresses; address && socketHandle < 0; address = address->ai_next)
		{
			const auto candidate = socket(address->ai_family, address->ai_socktype, address->ai_protocol);

			if (static_cast<intptr_t>(candidate) < 0)
				continue;

			if (connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen)) != 0)
			{
				CloseConnectionHandle(static_cast<intptr_t>(candidate), false);
				continue;
			}

			const int noDelay = 1;
			setsockopt(candidate, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

			socketHandle = static_cast<intptr_t>(candidate);
		}

		freeaddrinfo(addresses);

		if (socketHandle < 0)
		{
			if (!reportedFailure)
				Logger::Log(LogLevel::Error, "MEMORY", "Couldn't connect to the memory provider at %s:%u", host.c_str(), port);

			reportedFailure = true;
			return false;
		}
	}

	const auto endpointName = EndpointName(injectedDll, host, port);

	ByteWriter hello;
	hello.Put<uint32_t>(protocolVersion);

	const auto response = Exchange(helloOpcode, hello.bytes);

	if (!response || response->status != okStatus)
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s didn't answer Hello", endpointName.c_str());
		Disconnect();
		reportedFailure = true;
		return false;
	}

	ByteReader reader(response->body);
	const auto version = reader.Get<uint32_t>();
	capabilities = reader.Get<uint32_t>();

	if (reader.Failed() || version != protocolVersion)
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s speaks protocol version %u, UEDumper needs %u", endpointName.c_str(), version, protocolVersion);
		Disconnect();
		reportedFailure = true;
		return false;
	}

	Logger::Log(LogLevel::Info, "MEMORY", "Connected to %s (modules %s, regions %s, write %s, finds offsets %s)", endpointName.c_str(), capabilities & modulesCapability ? "yes" : "no",
		capabilities & regionsCapability ? "yes" : "no", capabilities & writeCapability ? "yes" : "no", capabilities & findOffsetsCapability ? "yes" : "no");

	reportedFailure = false;
	return true;
}

bool MemoryProvider::ConnectInjectedDll()
{
#if UEDUMPER_WINDOWS
	const std::wstring pipeName = FindInjectedDllPipe();

	if (pipeName.empty())
	{
		if (!reportedFailure)
			Logger::Log(LogLevel::Error, "MEMORY", "Couldn't find an injected UEMenu DLL. Inject UEMenu.dll into the game first.");

		reportedFailure = true;
		return false;
	}

	HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);

	if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY)
	{
		WaitNamedPipeW(pipeName.c_str(), 500);
		pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	}

	if (pipe == INVALID_HANDLE_VALUE)
	{
		if (!reportedFailure)
			Logger::Log(LogLevel::Error, "MEMORY", "Couldn't connect to the injected UEMenu DLL pipe");

		reportedFailure = true;
		return false;
	}

	socketHandle = reinterpret_cast<intptr_t>(pipe);
	return true;
#else
	if (!reportedFailure)
		Logger::Log(LogLevel::Error, "MEMORY", "The injected UEMenu DLL provider is only available on Windows");

	reportedFailure = true;
	return false;
#endif
}

void MemoryProvider::Disconnect()
{
	if (socketHandle >= 0)
		CloseConnectionHandle(socketHandle, injectedDll);

	socketHandle = -1;
	attachedProcessId = 0;
	pages.clear();
}

std::optional<MemoryProvider::Response> MemoryProvider::Exchange(const uint8_t opcode, const std::vector<std::byte>& body)
{
	if (socketHandle < 0)
		return std::nullopt;

	const auto endpointName = EndpointName(injectedDll, host, port);

	ByteWriter request;
	request.Put<uint32_t>(static_cast<uint32_t>(body.size() + 1));
	request.Put<uint8_t>(opcode);
	request.bytes.insert(request.bytes.end(), body.begin(), body.end());

	if (!SendAll(socketHandle, request.bytes.data(), request.bytes.size(), injectedDll))
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s closed the connection before receiving %s", endpointName.c_str(), OpcodeName(opcode));
		Disconnect();
		return std::nullopt;
	}

	uint32_t responseLength = 0;

	if (!ReceiveAll(socketHandle, reinterpret_cast<std::byte*>(&responseLength), sizeof(responseLength), injectedDll))
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s closed the connection while handling %s", endpointName.c_str(), OpcodeName(opcode));
		Disconnect();
		return std::nullopt;
	}

	if (responseLength == 0 || responseLength > maximumResponseSize)
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s answered %s with an invalid length of %u bytes", endpointName.c_str(), OpcodeName(opcode), responseLength);
		Disconnect();
		return std::nullopt;
	}

	std::vector<std::byte> payload(responseLength);

	if (!ReceiveAll(socketHandle, payload.data(), payload.size(), injectedDll))
	{
		Logger::Log(LogLevel::Error, "MEMORY", "%s closed the connection in the middle of its %s response", endpointName.c_str(), OpcodeName(opcode));
		Disconnect();
		return std::nullopt;
	}

	Response response;
	response.status = static_cast<uint8_t>(payload.front());
	response.body.assign(payload.begin() + 1, payload.end());

	return response;
}

bool MemoryProvider::EnsureAttached(const uint32_t processId)
{
	if (!processId || attachedProcessId == processId)
		return true;

	ByteWriter request;
	request.Put<uint32_t>(processId);

	const auto response = Exchange(attachOpcode, request.bytes);

	if (!response || response->status != okStatus)
		return false;

	if (attachedProcessId != processId)
		pages.clear();

	attachedProcessId = processId;
	return true;
}

std::optional<MemoryProvider::Response> MemoryProvider::Call(const uint8_t opcode, const std::vector<std::byte>& body, const uint32_t processId)
{
	for (int attempt = 0; attempt < 2; attempt++)
	{
		if (!Connect() || !EnsureAttached(processId))
			continue;

		if (auto response = Exchange(opcode, body))
			return response;
	}

	return std::nullopt;
}

std::vector<RunningProcess> MemoryProvider::ListProcesses()
{
	std::lock_guard lock(mutex);

	const auto response = Call(listProcessesOpcode, {}, 0);
	if (!response || response->status != okStatus)
		return {};

	ByteReader reader(response->body);
	const auto count = reader.Get<uint32_t>();

	std::vector<RunningProcess> processes;

	for (uint32_t index = 0; index < count && !reader.Failed(); index++)
	{
		RunningProcess process;
		process.processId = reader.Get<uint32_t>();
		process.threadCount = static_cast<int>(reader.Get<uint32_t>());
		process.name = reader.String();

		if (!reader.Failed())
			processes.push_back(std::move(process));
	}

	return processes;
}

std::expected<ProviderAttachment, AttachError> MemoryProvider::Attach(const uint32_t processId)
{
	std::lock_guard lock(mutex);

	ByteWriter request;
	request.Put<uint32_t>(processId);

	const auto response = Call(attachOpcode, request.bytes, 0);
	if (!response)
		return std::unexpected(AttachError::NotFound);

	if (response->status != okStatus)
		return std::unexpected(AttachErrorFor(response->status));

	ByteReader reader(response->body);

	ProviderAttachment attachment;
	attachment.processName = reader.String();
	attachment.mainModule.name = reader.String();
	attachment.mainModule.path = reader.String();
	attachment.mainModule.baseAddress = reader.Get<uint64_t>();
	attachment.mainModule.size = reader.Get<uint64_t>();

	if (reader.Failed() || !attachment.mainModule.baseAddress)
		return std::unexpected(AttachError::NoMainModule);

	if (attachedProcessId != processId)
		pages.clear();

	attachedProcessId = processId;

	return attachment;
}

std::optional<std::vector<Module>> MemoryProvider::Modules(const uint32_t processId)
{
	std::lock_guard lock(mutex);

	if (!Connect() || !(capabilities & modulesCapability))
		return std::nullopt;

	const auto response = Call(modulesOpcode, {}, processId);
	if (!response || response->status != okStatus)
		return std::nullopt;

	ByteReader reader(response->body);
	const auto count = reader.Get<uint32_t>();

	std::vector<Module> modules;

	for (uint32_t index = 0; index < count && !reader.Failed(); index++)
	{
		Module module;
		module.name = reader.String();
		module.path = reader.String();
		module.baseAddress = reader.Get<uint64_t>();
		module.size = reader.Get<uint64_t>();

		if (!reader.Failed())
			modules.push_back(std::move(module));
	}

	return modules;
}

std::optional<std::vector<MemoryRegion>> MemoryProvider::Regions(const uint32_t processId)
{
	std::lock_guard lock(mutex);

	if (!Connect() || !(capabilities & regionsCapability))
		return std::nullopt;

	const auto response = Call(regionsOpcode, {}, processId);
	if (!response || response->status != okStatus)
		return std::nullopt;

	ByteReader reader(response->body);
	const auto count = reader.Get<uint32_t>();

	std::vector<MemoryRegion> regions;

	for (uint32_t index = 0; index < count && !reader.Failed(); index++)
	{
		MemoryRegion region;
		region.baseAddress = reader.Get<uint64_t>();
		region.size = reader.Get<uint64_t>();
		region.protection = reader.String();
		region.path = reader.String();

		if (!reader.Failed())
			regions.push_back(std::move(region));
	}

	return regions;
}

std::optional<ProviderOffsets> MemoryProvider::FindOffsets(const uint32_t processId)
{
	std::lock_guard lock(mutex);

	if (!Connect() || !(capabilities & findOffsetsCapability))
		return std::nullopt;

	const auto response = Call(findOffsetsOpcode, {}, processId);
	if (!response || response->status != okStatus)
		return std::nullopt;

	ByteReader reader(response->body);

	ProviderOffsets offsets;
	offsets.engineVersion = reader.String();

	const auto foundCount = reader.Get<uint32_t>();

	for (uint32_t index = 0; index < foundCount && !reader.Failed(); index++)
	{
		ProviderOffset found;
		found.name = reader.String();
		found.module = reader.String();
		found.rva = reader.Get<uint64_t>();
		found.vtableIndex = reader.Get<int32_t>();
		found.method = reader.String();

		offsets.found.push_back(std::move(found));
	}

	const auto failureCount = reader.Get<uint32_t>();

	for (uint32_t index = 0; index < failureCount && !reader.Failed(); index++)
		offsets.failures.push_back(reader.String());

	if (reader.Failed())
		return std::nullopt;

	return offsets;
}

std::optional<std::vector<std::optional<std::vector<std::byte>>>> MemoryProvider::ReadEntries(const uint32_t processId, const std::vector<ReadEntry>& entries)
{
	ByteWriter request;
	request.Put<uint32_t>(static_cast<uint32_t>(entries.size()));

	for (const auto& entry : entries)
	{
		request.Put<uint64_t>(entry.address);
		request.Put<uint32_t>(entry.size);
	}

	const auto response = Call(readOpcode, request.bytes, processId);
	if (!response || response->status != okStatus)
		return std::nullopt;

	ByteReader reader(response->body);
	std::vector<std::optional<std::vector<std::byte>>> results;

	for (const auto& entry : entries)
	{
		const auto readOk = reader.Get<uint8_t>();

		if (reader.Failed())
			return std::nullopt;

		if (!readOk)
		{
			results.emplace_back();
			continue;
		}

		const auto bytes = reader.Bytes(entry.size);

		if (reader.Failed())
			return std::nullopt;

		results.emplace_back(std::vector<std::byte>(bytes.begin(), bytes.end()));
	}

	return results;
}

bool MemoryProvider::ReadUncached(const uint32_t processId, const uint64_t address, std::byte* buffer, const size_t size)
{
	const auto whole = ReadEntries(processId, { { address, static_cast<uint32_t>(size) } });

	if (whole && whole->front())
	{
		std::memcpy(buffer, whole->front()->data(), size);
		return true;
	}

	bool complete = true;
	size_t done = 0;

	while (done < size)
	{
		std::vector<ReadEntry> entries;
		std::vector<size_t> entryOffsets;

		for (size_t offset = done; offset < size && entries.size() < pagesPerBatch;)
		{
			const uint64_t current = address + offset;
			const size_t chunk = std::min<size_t>(size - offset, pageSize - (current & (pageSize - 1)));

			entries.push_back({ current, static_cast<uint32_t>(chunk) });
			entryOffsets.push_back(offset);
			offset += chunk;
		}

		const auto results = ReadEntries(processId, entries);

		for (size_t index = 0; index < entries.size(); index++)
		{
			auto* destination = buffer + entryOffsets[index];
			const auto& result = results ? (*results)[index] : std::nullopt;

			if (result)
				std::memcpy(destination, result->data(), entries[index].size);
			else
			{
				std::memset(destination, 0, entries[index].size);
				complete = false;
			}
		}

		done = entryOffsets.back() + entries.back().size;
	}

	return complete;
}

void MemoryProvider::LoadPages(const uint32_t processId, const std::vector<ReadEntry>& missingPages, const Clock::duration lifetime)
{
	const auto results = ReadEntries(processId, missingPages);
	const auto expiryTime = Clock::now() + lifetime;

	for (size_t index = 0; index < missingPages.size(); index++)
	{
		auto& page = pages[missingPages[index].address];
		const auto& result = results ? (*results)[index] : std::nullopt;

		page.readable = result.has_value();
		page.expiryTime = expiryTime;

		if (result)
			std::memcpy(page.bytes.data(), result->data(), pageSize);
	}
}

void MemoryProvider::HoldPages()
{
	std::lock_guard lock(mutex);

	if (pageHoldDepth++ == 0)
		pages.clear();
}

void MemoryProvider::ReleasePages()
{
	std::lock_guard lock(mutex);

	pageHoldDepth--;
}

bool MemoryProvider::IsFresh(const CachedPage& page, const Clock::time_point now) const
{
	return pageHoldDepth > 0 || now <= page.expiryTime;
}

void MemoryProvider::Prefetch(const uint32_t processId, const std::span<const uint64_t> addresses, const size_t size)
{
	if (size == 0)
		return;

	std::lock_guard lock(mutex);

	const auto now = Clock::now();

	std::vector<uint64_t> wantedPages;

	for (const uint64_t address : addresses)
	{
		if (address == 0 || address + size < address)
			continue;

		for (uint64_t page = address & pageMask; page < address + size; page += pageSize)
			wantedPages.push_back(page);
	}

	std::ranges::sort(wantedPages);

	const auto duplicates = std::ranges::unique(wantedPages);
	wantedPages.erase(duplicates.begin(), duplicates.end());

	std::vector<ReadEntry> missingPages;

	for (const uint64_t page : wantedPages)
	{
		const auto cached = pages.find(page);

		if (cached == pages.end() || !IsFresh(cached->second, now))
			missingPages.push_back({ page, static_cast<uint32_t>(pageSize) });
	}

	if (missingPages.size() > maximumCachedPages)
		missingPages.resize(maximumCachedPages);

	if (pages.size() + missingPages.size() > maximumCachedPages)
		pages.clear();

	for (size_t first = 0; first < missingPages.size(); first += pagesPerBatch)
	{
		const auto batchBegin = missingPages.begin() + static_cast<std::ptrdiff_t>(first);
		const auto batchSize = static_cast<std::ptrdiff_t>(std::min(pagesPerBatch, missingPages.size() - first));

		LoadPages(processId, { batchBegin, batchBegin + batchSize }, prefetchedPageLifetime);
	}
}

bool MemoryProvider::Read(const uint32_t processId, const uint64_t address, void* buffer, const size_t size)
{
	if (size == 0)
		return true;

	constexpr uint64_t unmappedStart = ~(readAheadSize - 1);

	if (address >= unmappedStart || size > unmappedStart - address)
	{
		std::memset(buffer, 0, size);
		return false;
	}

	std::lock_guard lock(mutex);

	auto* bytes = static_cast<std::byte*>(buffer);

	if (size > uncachedReadSize)
		return ReadUncached(processId, address, bytes, size);

	const auto now = Clock::now();
	const uint64_t firstPage = address & pageMask;
	const uint64_t lastPage = (address + size - 1) & pageMask;

	std::vector<ReadEntry> missingPages;

	const auto addMissingPages = [&](const uint64_t first, const uint64_t last)
	{
		for (uint64_t page = first; page <= last; page += pageSize)
		{
			const auto cached = pages.find(page);

			if (cached == pages.end() || !IsFresh(cached->second, now))
				missingPages.push_back({ page, static_cast<uint32_t>(pageSize) });
		}
	};

	addMissingPages(firstPage, lastPage);

	if (!missingPages.empty() && pageHoldDepth > 0)
	{
		missingPages.clear();
		addMissingPages(firstPage & ~(readAheadSize - 1), lastPage | (readAheadSize - pageSize));
	}

	if (!missingPages.empty())
	{
		if (pages.size() + missingPages.size() > maximumCachedPages)
			pages.clear();

		LoadPages(processId, missingPages, pageLifetime);
	}

	bool complete = true;

	for (uint64_t page = firstPage; page <= lastPage; page += pageSize)
	{
		const auto& cached = pages[page];

		const uint64_t copyStart = std::max(address, page);
		const uint64_t copyEnd = std::min(address + size, page + pageSize);
		auto* destination = bytes + (copyStart - address);

		if (cached.readable)
			std::memcpy(destination, cached.bytes.data() + (copyStart - page), copyEnd - copyStart);
		else
		{
			std::memset(destination, 0, copyEnd - copyStart);
			complete = false;
		}
	}

	return complete;
}

bool MemoryProvider::Write(const uint32_t processId, const uint64_t address, const void* buffer, const size_t size)
{
	std::lock_guard lock(mutex);

	if (!Connect() || !(capabilities & writeCapability))
		return false;

	for (uint64_t page = address & pageMask; page < address + size; page += pageSize)
		pages.erase(page);

	ByteWriter request;
	request.Put<uint64_t>(address);
	request.Put<uint32_t>(static_cast<uint32_t>(size));

	const auto* sourceBytes = static_cast<const std::byte*>(buffer);
	request.bytes.insert(request.bytes.end(), sourceBytes, sourceBytes + size);

	const auto response = Call(writeOpcode, request.bytes, processId);

	return response && response->status == okStatus;
}
