#pragma once

#include <cstddef>
#include <string>

// Saves digitan.fans images of umas to PartnerLookups\ in the game directory.
// Failures are written to PartnerLookups\lookup.log.
namespace partner_lookup
{
	// Takes a decompressed server response. Starts a background download when it holds
	//  - a newly created partner ID (only the ID is sent), or
	//  - a saved practice partner (the uma's data is sent, without trainer IDs).
	// Each uma is downloaded once per game session.
	void on_response(const char* data, size_t size);

	// Appends a line to PartnerLookups\lookup.log
	void log_line(const std::string& message);
}
