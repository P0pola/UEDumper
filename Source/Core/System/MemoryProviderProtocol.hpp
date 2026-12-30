#pragma once

#include <cstdint>

namespace MemoryProviderProtocol
{
	inline constexpr uint32_t protocolVersion = 1;
	inline constexpr uint32_t modulesCapability = 1 << 0;
	inline constexpr uint32_t regionsCapability = 1 << 1;
	inline constexpr uint32_t writeCapability = 1 << 2;
	inline constexpr uint32_t findOffsetsCapability = 1 << 3;

	inline constexpr uint8_t helloOpcode = 0x01;
	inline constexpr uint8_t listProcessesOpcode = 0x02;
	inline constexpr uint8_t attachOpcode = 0x03;
	inline constexpr uint8_t modulesOpcode = 0x04;
	inline constexpr uint8_t regionsOpcode = 0x05;
	inline constexpr uint8_t readOpcode = 0x06;
	inline constexpr uint8_t writeOpcode = 0x07;
	inline constexpr uint8_t findOffsetsOpcode = 0x08;

	inline constexpr uint8_t okStatus = 0;
	inline constexpr uint8_t notFoundStatus = 1;
	inline constexpr uint8_t accessDeniedStatus = 2;
	inline constexpr uint8_t noMainModuleStatus = 3;
	inline constexpr uint8_t notSupportedStatus = 4;
	inline constexpr uint8_t failedStatus = 5;

	inline constexpr uint32_t maximumResponseSize = 0x40000000;
	inline constexpr uint32_t maximumRequestSize = 0x04000000;
	inline constexpr uint32_t maximumReadSize = 0x01000000;

#if defined(_WIN32)
	inline constexpr wchar_t injectedDllPipeRoot[] = L"\\\\.\\pipe\\";
	inline constexpr wchar_t injectedDllPipePrefix[] = L"\\\\.\\pipe\\ntedumper-";
	inline constexpr wchar_t injectedDllPipeSearch[] = L"\\\\.\\pipe\\ntedumper-*";
#endif
}
