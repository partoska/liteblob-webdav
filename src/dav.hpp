/*
 * LiteBlob WebDAV plugin - Stores LiteBlob objects on a WebDAV server.
 * Copyright (C) 2026 Fabrika Charvat s.r.o. All rights reserved.
 * Developed by Partoska Laboratory team, <https://lab.partoska.com>
 *
 * MIT License
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * You can contact the author(s) via email at ask <at> partoska.com.
 */

#ifndef LB_WEBDAV_DAV_HPP_
#define LB_WEBDAV_DAV_HPP_

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Includes
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

// WebDAV helpers without network access: names and paths, the layout file
// and an incremental parser for PROPFIND (multistatus) responses.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace lbdav
{

// True for a lowercase UUID as LiteBlob uses them (8-4-4-4-12 hex digits).
bool is_uuid (std::string_view id);

// True for a shard folder name: two lowercase hex digits.
bool is_shard_name (std::string_view name);

// True for a temporary file of the plugin: <uuid>.<16 hex digits> with .ini
// for metadata, or with .a or .b from trying the server out, and
// store-id.<16 hex digits>.
bool is_temp_name (std::string_view name);

// The shard folders of an id: "" for depth 0, "a1/" for depth 1 and
// "3f/a1/" for depth 2, from the id's last four hex digits.
std::string shard (std::string_view id, int depth);

// Percent-encodes a path, keeping '/' and the unreserved characters.
std::string encode_path (std::string_view path);

// Decodes %XX sequences; invalid ones stay as they are.
std::string decode_percent (std::string_view text);

// The decoded path of an href or URL, without scheme, host, query and
// trailing slashes: "https://h/a/b%20c/" and "/a/b c" both give "/a/b c".
std::string href_path (std::string_view href);

// The last segment of a path from href_path().
std::string last_segment (std::string_view path);

// Checks a relative store or meta path: segments without "." and "..".
bool valid_relative_path (std::string_view path);

// The layout file (<store>/.liteblob).
struct layout
{
  int depth = 0;
  bool plain = true; // There may be bodies without a version.
};

std::string layout_text (const layout &l);

// The layout in a file, or nullopt when it has no depth (0, 1 or 2)
// or another format than 1.
std::optional<layout> parse_layout (std::string_view text);

// One <response> of a multistatus body.
struct entry
{
  std::string href;                    // As sent, entities decoded.
  bool typed = false;                  // A resourcetype came with status 200.
  bool collection = false;             // It is a collection (folder).
  std::optional<std::uint64_t> length; // getcontentlength, when sent.
  std::string last_modified;           // getlastmodified, when sent.
};

// Parses a multistatus body fed in pieces, calling a function for every
// complete <response>. Every resource needs its href and a successful
// resourcetype, since an unrecognised collection would hide its children.
// Element names are matched without their prefix. DTDs are refused.
class multistatus_parser
{
public:
  // fn returns false to stop parsing.
  explicit multistatus_parser (std::function<bool (const entry &)> fn);

  // Parses more of the body; false when fn stopped it or it is malformed.
  bool feed (std::string_view data);

  // True when fn stopped the parsing.
  bool
  stopped () const
  {
    return _stopped;
  }

  // True when a whole multistatus element was seen and nothing was wrong.
  bool
  complete () const
  {
    return _complete && !_broken && _buffer.empty ()
           && _text.find_first_not_of (" \t\r\n") == std::string::npos;
  }

private:
  bool handle_tag (std::string_view tag);
  void end_element ();

  std::function<bool (const entry &)> _fn;
  std::string _buffer;
  std::string _text;
  struct element
  {
    std::string name;
    std::size_t parent;
  };
  std::vector<element> _open;
  std::string _path;
  bool _seen_response = false;
  bool _complete = false;
  bool _stopped = false;
  bool _broken = false;
  entry _entry;
  // Properties of the current propstat, merged on status 200.
  entry _props;
  bool _prop_ok = false;
};

// Decodes the five XML entities and numeric character references.
std::string decode_entities (std::string_view text);

} // namespace lbdav

#endif
