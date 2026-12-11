#include "ATDrawNet.h"
#include "jsoncpp/json.h"

#pragma comment(lib, "libssl_static.lib")
#pragma comment(lib, "libcrypto_static.lib")

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "cpphttplib/httplib.h"

#include <openssl/sha.h>
#include <winioctl.h>
#include <cstdio>
#include <vector>
#include <cstring>
#include <cctype>

namespace
{
	// 与云端 api-reference.md 1.1 一致的规范化：只保留 0-9A-Z，占位垃圾值一律当空
	std::string CleanHwidPart(const std::string& raw)
	{
		std::string t;
		t.reserve(raw.size());
		for (unsigned char c : raw)
		{
			if (std::isalnum(c)) t += static_cast<char>(std::toupper(c));
		}
		if (t.empty()) return "";

		bool allZero = true, allF = true;
		for (char c : t)
		{
			if (c != '0') allZero = false;
			if (c != 'F') allF = false;
		}
		if (allZero) return "";
		if (t.size() >= 8 && allF) return "";

		static const char* garbage[] =
		{
			"NONE", "NULL", "TOBEFILLEDBYOEM", "DEFAULTSTRING", "SYSTEMSERIALNUMBER", "NOTSPECIFIED", "INVALID",
			"03000200040005000006000700080009", "00020003000405000006000700080009"
		};
		for (const char* g : garbage) if (t == g) return "";

		return t;
	}

	std::string Sha256Hex(const std::string& text)
	{
		unsigned char digest[SHA256_DIGEST_LENGTH] = { 0 };
		SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest);
		static const char* hex = "0123456789abcdef";
		std::string out;
		out.reserve(SHA256_DIGEST_LENGTH * 2);
		for (unsigned char b : digest)
		{
			out += hex[b >> 4];
			out += hex[b & 0x0F];
		}
		return out;
	}

	std::vector<unsigned char> ReadSmbiosTable()
	{
		const DWORD size = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
		if (size == 0) return {};

		std::vector<unsigned char> buf(size);
		const DWORD got = GetSystemFirmwareTable('RSMB', 0, buf.data(), size);
		if (got == 0) return {};

		buf.resize(got);
		return buf;
	}

	std::string SmbiosString(const unsigned char* strArea, size_t areaLen, BYTE index)
	{
		if (index == 0 || areaLen == 0) return "";

		size_t cur = 0;
		BYTE no = 1;
		while (cur < areaLen)
		{
			const char* str = reinterpret_cast<const char*>(strArea) + cur;
			size_t len = strnlen(str, areaLen - cur);
			if (no == index) return std::string(str, len);

			cur += len + 1;
			no++;
			if (cur >= areaLen) break;
		}
		return "";
	}

	struct SmbiosInfo
	{
		std::string uuid;	// 已转成 Windows/GUID 文本顺序的 32 位十六进制
		std::string board;
		std::string bios;
	};

	SmbiosInfo ParseSmbios()
	{
		SmbiosInfo info;

		const std::vector<unsigned char> buf = ReadSmbiosTable();
		if (buf.size() < 8) return info;

		// RawSMBIOSData: BYTE Used20; BYTE Major; BYTE Minor; BYTE DmiRevision; DWORD Length; BYTE SMBIOSTableData[]
		DWORD tableLen = 0;
		std::memcpy(&tableLen, buf.data() + 4, sizeof(tableLen));
		if (tableLen == 0 || 8 + static_cast<size_t>(tableLen) > buf.size())
			tableLen = static_cast<DWORD>(buf.size() - 8);

		const unsigned char* p = buf.data() + 8;
		const unsigned char* end = p + tableLen;
		while (p + 4 <= end)
		{
			const BYTE type = p[0];
			const BYTE len = p[1];
			if (len < 4 || p + len > end) break;

			const unsigned char* strArea = p + len;
			const unsigned char* q = strArea;
			while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) q++;
			const size_t areaLen = static_cast<size_t>(q - strArea);

			if (type == 0 && len >= 0x09 && info.bios.empty())
			{
				info.bios = SmbiosString(strArea, areaLen, p[0x07]);
			}
			else if (type == 1 && len >= 0x19 && info.uuid.empty())
			{
				// SMBIOS 的 UUID 前 3 组是小端存放，转成 GUID 文本顺序后与 Windows WMI 一致
				const unsigned char* u = p + 0x08;
				unsigned char g[16];
				g[0] = u[3]; g[1] = u[2]; g[2] = u[1]; g[3] = u[0];
				g[4] = u[5]; g[5] = u[4];
				g[6] = u[7]; g[7] = u[6];
				std::memcpy(g + 8, u + 8, 8);

				char hexbuf[33] = { 0 };
				for (int i = 0; i < 16; i++) std::snprintf(hexbuf + i * 2, 3, "%02X", g[i]);
				info.uuid.assign(hexbuf, 32);
			}
			else if (type == 2 && len >= 0x08 && info.board.empty())
			{
				info.board = SmbiosString(strArea, areaLen, p[0x07]);
			}

			if (type == 0x7F) break;
			p = q + 2;
		}

		return info;
	}

	std::string GetSystemDiskSerial()
	{
		wchar_t winDir[MAX_PATH] = { 0 };
		if (!GetWindowsDirectoryW(winDir, MAX_PATH)) return "";
		if (winDir[1] != L':') return "";

		const std::wstring volumePath = std::wstring(L"\\\\.\\") + winDir[0] + L":";
		HANDLE hVolume = CreateFileW(volumePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (hVolume == INVALID_HANDLE_VALUE) return "";

		VOLUME_DISK_EXTENTS extents = { 0 };
		DWORD returned = 0;
		const BOOL okVolume = DeviceIoControl(hVolume, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
			nullptr, 0, &extents, sizeof(extents), &returned, nullptr) || GetLastError() == ERROR_MORE_DATA;
		CloseHandle(hVolume);
		if (!okVolume || extents.NumberOfDiskExtents == 0) return "";

		const std::wstring diskPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(extents.Extents[0].DiskNumber);
		HANDLE hDisk = CreateFileW(diskPath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (hDisk == INVALID_HANDLE_VALUE) return "";

		STORAGE_PROPERTY_QUERY query = { 0 };
		query.PropertyId = StorageDeviceProperty;
		query.QueryType = PropertyStandardQuery;

		std::vector<unsigned char> descBuf(4096);
		returned = 0;
		const BOOL okDisk = DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY,
			&query, sizeof(query), descBuf.data(), static_cast<DWORD>(descBuf.size()), &returned, nullptr);
		CloseHandle(hDisk);
		if (!okDisk) return "";

		const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(descBuf.data());
		if (desc->SerialNumberOffset == 0 || desc->SerialNumberOffset >= descBuf.size()) return "";

		const char* serial = reinterpret_cast<const char*>(descBuf.data()) + desc->SerialNumberOffset;
		return CleanHwidPart(std::string(serial));
	}
}

// 机器码：yfyw-hwid-v2:<uuid>|<board>|<bios>，SHA-256 小写十六进制
std::string GetMachineCode()
{
	const SmbiosInfo info = ParseSmbios();

	const std::string uuid = CleanHwidPart(info.uuid);
	const std::string board = CleanHwidPart(info.board);
	const std::string bios = CleanHwidPart(info.bios);
	if (uuid.empty() && board.empty() && bios.empty()) return "";

	return Sha256Hex("yfyw-hwid-v2:" + uuid + "|" + board + "|" + bios);
}

// 磁盘锚点：yfyw-disk-v1:<系统盘序列号>，SHA-256 小写十六进制
std::string GetDiskCode()
{
	const std::string serial = GetSystemDiskSerial();
	if (serial.empty()) return "";

	return Sha256Hex("yfyw-disk-v1:" + serial);
}

std::string GetAppUpdateInformation(std::string os, std::string arch, std::string version)
{
	httplib::Result res;
	httplib::Headers headers =
	{
		{ "Cache-Control", "no-cache" },
		{ "Pragma", "no-cache" }
	};

	std::string query = "/apps/atdraw/api.php?route=app_update&os=" + os + "&arch=" + arch + "&version=" + version;

	{
		httplib::SSLClient scli("api.yfyw.top");
		scli.set_follow_location(true);
		scli.set_connection_timeout(5);
		scli.set_read_timeout(10);

		res = scli.Get(query.c_str(), headers);
		if (!res || res->status != 200)
		{
			httplib::Client cli("api.yfyw.top");
			cli.set_follow_location(true);
			cli.set_connection_timeout(5);
			cli.set_read_timeout(10);

			res = cli.Get(query.c_str(), headers);
		}

		if (res && res->status == 200)
		{
			std::string body = res->body;
			if (body.compare(0, 3, "\xEF\xBB\xBF") == 0) body = body.substr(3);
			return body;
		}
	}

	return "Error";
}

bool ReportDevicePing(std::string deviceKey, std::string deviceName, std::string machineCode, std::string diskCode, std::string appVersion)
{
	if (deviceKey.empty()) return false;

	httplib::SSLClient scli("api.yfyw.top");
	scli.set_follow_location(true);
	scli.set_connection_timeout(5);
	scli.set_read_timeout(10);

	Json::Value body;
	body["device_key"] = deviceKey;
	body["device_name"] = deviceName;
	body["os"] = "Windows";
	if (!machineCode.empty()) body["machine_code"] = machineCode;
	if (!diskCode.empty()) body["disk_code"] = diskCode;
	if (!appVersion.empty()) body["app_version"] = appVersion;

	Json::StreamWriterBuilder builder;
	builder["indentation"] = "";
	std::string bodyStr = Json::writeString(builder, body);

	auto res = scli.Post("/apps/atdraw/api.php?route=client_ping", bodyStr, "application/json");
	return res && res->status == 200;
}
bool DownloadEdition(std::string domain, std::string path, std::wstring directory, std::wstring fileName, std::atomic_ullong& downloadedSize, std::string referer)
{
	httplib::Result res;
	httplib::Headers headers =
	{
		{ "Cache-Control", "no-cache" },
		{ "Pragma", "no-cache" },
		{ "Referer", referer.c_str() }
	};

	std::ofstream file;
	auto callback = [&](const char* data, size_t data_length)
		{
			file.write(data, data_length);
			downloadedSize += data_length;
			return true;
		};

	{
		file.open(directory + fileName, std::ios::binary | std::ios::out | std::ios::trunc);
		if (file)
		{
			file.seekp(0);

			// 使用 Https
			httplib::SSLClient scli(domain);
			scli.set_follow_location(true);
			scli.set_connection_timeout(5);
			res = scli.Get(path.c_str(), callback);
		}
		file.close();
	}
	if (!(res && res->status == 200))
	{
		file.open(directory + fileName, std::ios::binary | std::ios::out | std::ios::trunc);
		if (file)
		{
			file.seekp(0);

			// 使用 Http
			httplib::Client cli(domain);
			cli.set_follow_location(true);
			cli.set_connection_timeout(5);
			res = cli.Get(path.c_str(), callback);
		}
		file.close();
	}

	if (res && res->status == 200) return true;
	return false;
}