#pragma once

/*  This file is part of Imagine.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with Imagine.  If not, see <http://www.gnu.org/licenses/> */

#include <imagine/util/boost/static_string/static_string.hpp>
#include <format>
#include <string_view>

namespace IG
{

template <size_t N>
using StaticString = boost::static_string<N>;

}

namespace std
{

// Without this, std::format treats a static_string as a range of chars
// and prints it like ['a', 'b', 'c'] instead of as text.
template <size_t N>
struct formatter<boost::static_string<N>, char> : formatter<string_view, char>
{
	auto format(const boost::static_string<N> &str, format_context &ctx) const
	{
		return formatter<string_view, char>::format(string_view{str}, ctx);
	}
};

}
