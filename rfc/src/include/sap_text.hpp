#pragma once

#include <string>

namespace duckdb
{
	// Blanks at the ends of a text, for every text that may come from SAP or a user.
	//
	// Not StringUtil::Trim: up to DuckDB 1.5 it takes every byte above 0x7F at the end for a
	// blank, so 'Malmö' became 'Malm', 'città' 'citt', and a Japanese text empty.
	namespace erpl_text
	{
		// What uc2std(..., rtrim = true) removes.
		inline bool IsBlank(char c)
		{
			return c == '\0' || c == ' ' || (c >= '\t' && c <= '\r');
		}

		inline void RTrim(std::string &text)
		{
			auto end = text.size();
			while (end > 0 && IsBlank(text[end - 1])) {
				end--;
			}
			text.resize(end);
		}

		inline void Trim(std::string &text)
		{
			RTrim(text);
			std::string::size_type start = 0;
			while (start < text.size() && IsBlank(text[start])) {
				start++;
			}
			text.erase(0, start);
		}
	} // namespace erpl_text
} // namespace duckdb
