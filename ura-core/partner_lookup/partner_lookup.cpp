#include "partner_lookup.hpp"

// keeps the min/max macros from breaking rapidjson
#define NOMINMAX
#include <Windows.h>
#include <winhttp.h>

#include <msgpack11.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace partner_lookup
{
	void log_line(const std::string& message)
	{
		static std::mutex log_mutex;
		std::lock_guard<std::mutex> lock(log_mutex);
		std::error_code ec;
		std::filesystem::create_directories("PartnerLookups", ec);
		std::ofstream log("PartnerLookups\\lookup.log", std::ios::app);
		log << message << '\n';
	}
}

namespace
{
	using partner_lookup::log_line;

	constexpr const wchar_t* kHost = L"www.digitan.fans";
	// Which parts of the card the site draws; sparks and lineage are left out
	constexpr const char* kSections = "support-cards%2Cskills%2Cskill-points%2Cbonus-affinity";
	constexpr size_t kMaxImageBytes = 20 * 1024 * 1024;
	const std::filesystem::path kOutputDir = "PartnerLookups";

	struct Handle
	{
		HINTERNET value;
		Handle(HINTERNET handle) : value(handle) {}
		~Handle() { if (value) WinHttpCloseHandle(value); }
		Handle(const Handle&) = delete;
		Handle& operator=(const Handle&) = delete;
		operator HINTERNET() const { return value; }
	};

	// GET when json is empty, otherwise POST it
	bool https_request(const std::string& path, const std::string& json, DWORD& status, std::vector<char>& body)
	{
		Handle session = WinHttpOpen(L"ura-core", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
			WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		if (!session)
			return false;
		// resolve, connect, send, receive; the site can take a while to draw the image
		WinHttpSetTimeouts(session, 10000, 10000, 10000, 60000);

		Handle connection = WinHttpConnect(session, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
		if (!connection)
			return false;

		const std::wstring wide_path(path.begin(), path.end());
		Handle request = WinHttpOpenRequest(connection, json.empty() ? L"GET" : L"POST", wide_path.c_str(), nullptr,
			WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
		if (!request)
			return false;

		const wchar_t* headers = json.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Content-Type: application/json";
		const DWORD headers_length = json.empty() ? 0 : static_cast<DWORD>(-1);
		const DWORD length = static_cast<DWORD>(json.size());
		if (!WinHttpSendRequest(request, headers, headers_length,
			json.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(json.data()), length, length, 0)
			|| !WinHttpReceiveResponse(request, nullptr))
			return false;

		DWORD size = sizeof(status);
		if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
			return false;

		for (;;)
		{
			DWORD available = 0;
			if (!WinHttpQueryDataAvailable(request, &available))
				return false;
			if (available == 0)
				return true;
			if (body.size() + available > kMaxImageBytes)
				return false;

			const size_t offset = body.size();
			body.resize(offset + available);
			DWORD read = 0;
			if (!WinHttpReadData(request, body.data() + offset, available, &read))
				return false;
			body.resize(offset + read);
		}
	}

	bool is_png(const std::vector<char>& body)
	{
		static constexpr char signature[] = { '\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n' };
		return body.size() >= sizeof(signature) && std::equal(signature, signature + sizeof(signature), body.begin());
	}

	// Downloads one image and writes it to PartnerLookups\<name>.png
	bool download(const std::string& name, const std::string& path, const std::string& json)
	{
		DWORD status = 0;
		std::vector<char> body;
		if (!https_request(path + "?sections=" + kSections, json, status, body))
		{
			log_line(name + ": request failed, Windows error " + std::to_string(GetLastError()));
			return false;
		}
		if (status != 200 || !is_png(body))
		{
			const std::string reply(body.begin(), body.begin() + std::min(body.size(), size_t{ 300 }));
			log_line(name + ": HTTP " + std::to_string(status) + " " + reply);
			return false;
		}

		std::error_code ec;
		std::filesystem::create_directories(kOutputDir, ec);
		const std::filesystem::path file = kOutputDir / (name + ".png");
		std::ofstream out(file, std::ios::binary);
		out.write(body.data(), body.size());
		if (!out)
		{
			log_line(name + ": could not write " + file.string());
			return false;
		}

		log_line(name + ": saved " + file.string());
		return true;
	}

	// Downloads on a background thread so the game is not held up
	void download_once(const std::string& name, const std::string& path, const std::string& json)
	{
		static std::mutex seen_mutex;
		static std::unordered_set<std::string> seen;
		{
			std::lock_guard<std::mutex> lock(seen_mutex);
			if (!seen.insert(name).second)
				return;
		}

		log_line(name + ": downloading");
		std::thread([name, path, json]
			{
				// An exception leaving a thread would close the game
				try
				{
					if (!download(name, path, json))
					{
						// let the next occurrence try again
						std::lock_guard<std::mutex> lock(seen_mutex);
						seen.erase(name);
					}
				}
				catch (...)
				{
				}
			}).detach();
	}

	bool ends_with(const std::string& text, std::string_view suffix)
	{
		return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
	}

	// msgpack to JSON, dropping trainer IDs and names
	void write_json(rapidjson::Writer<rapidjson::StringBuffer>& writer, const msgpack11::MsgPack& value)
	{
		using Type = msgpack11::MsgPack;
		switch (value.type())
		{
		case Type::BOOL:
			writer.Bool(value.bool_value());
			break;
		case Type::UINT8:
		case Type::UINT16:
		case Type::UINT32:
		case Type::UINT64:
			writer.Uint64(value.uint64_value());
			break;
		case Type::INT8:
		case Type::INT16:
		case Type::INT32:
		case Type::INT64:
			writer.Int64(value.int64_value());
			break;
		case Type::FLOAT32:
		case Type::FLOAT64:
			writer.Double(value.number_value());
			break;
		case Type::STRING:
			writer.String(value.string_value().c_str(), static_cast<rapidjson::SizeType>(value.string_value().size()));
			break;
		case Type::ARRAY:
			writer.StartArray();
			for (const auto& item : value.array_items())
				write_json(writer, item);
			writer.EndArray();
			break;
		case Type::OBJECT:
			writer.StartObject();
			for (const auto& entry : value.object_items())
			{
				const std::string& key = entry.first.string_value();
				if (ends_with(key, "viewer_id") || ends_with(key, "_name"))
					continue;
				writer.Key(key.c_str(), static_cast<rapidjson::SizeType>(key.size()));
				write_json(writer, entry.second);
			}
			writer.EndObject();
			break;
		default:
			writer.Null();
			break;
		}
	}

	bool contains(std::string_view text, std::string_view part)
	{
		return text.find(part) != std::string_view::npos;
	}
}

namespace partner_lookup
{
	void on_response(const char* data, size_t size)
	{
		// Runs on the game's thread for every response, so parse only the ones that matter
		const std::string_view text(data, size);
		if (!contains(text, "partner_id") && !contains(text, "add_partner_info"))
			return;

		try
		{
			std::string error;
			const msgpack11::MsgPack response = msgpack11::MsgPack::parse(std::string(text), error);
			if (!error.empty())
			{
				log_line("Could not parse a partner reply: " + error);
				return;
			}
			const msgpack11::MsgPack& body = response["data"];

			// Reply to creating a partner ID for one of your own umas
			const msgpack11::MsgPack& partner_id = body["partner_id"];
			if (partner_id.is_int())
			{
				const uint64_t value = partner_id.uint64_value();
				if (value >= 100000000 && value <= 999999999)
				{
					const std::string id = std::to_string(value);
					download_once(id, "/api/partners/" + id + "/image", "");
				}
			}

			// Reply to saving someone's uma as a practice partner; it has no partner ID
			const msgpack11::MsgPack& uma = body["add_partner_info"];
			if (uma.is_object() && uma["card_id"].int_value() > 0)
			{
				rapidjson::StringBuffer buffer;
				rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
				write_json(writer, uma);

				const std::string name = "saved_" + std::to_string(uma["card_id"].int_value())
					+ "_" + std::to_string(uma["rank_score"].int_value())
					+ "_" + std::to_string(uma["owner_trained_chara_id"].int_value());
				download_once(name, "/api/umas/image", buffer.GetString());
			}
		}
		catch (...)
		{
			log_line("Could not read a partner response");
		}
	}
}
