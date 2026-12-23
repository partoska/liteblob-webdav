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

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Includes
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "dav.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace lbdav
{

namespace
{

// Unparsed input kept while waiting for the end of a tag.
constexpr std::size_t MAX_PENDING = 1024 * 1024;

bool
is_lower_hex (char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

int
hex_value (char c)
{
  if (c >= '0' && c <= '9')
    {
      return c - '0';
    }
  if (c >= 'a' && c <= 'f')
    {
      return c - 'a' + 10;
    }
  if (c >= 'A' && c <= 'F')
    {
      return c - 'A' + 10;
    }
  return -1;
}

std::string_view
trim (std::string_view s)
{
  const auto space = [] (char c)
    { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!s.empty () && space (s.front ()))
    {
      s.remove_prefix (1);
    }
  while (!s.empty () && space (s.back ()))
    {
      s.remove_suffix (1);
    }
  return s;
}

void
append_utf8 (std::string &out, unsigned long cp)
{
  if (cp < 0x80)
    {
      out += static_cast<char> (cp);
    }
  else if (cp < 0x800)
    {
      out += static_cast<char> (0xc0 | (cp >> 6));
      out += static_cast<char> (0x80 | (cp & 0x3f));
    }
  else if (cp < 0x10000)
    {
      out += static_cast<char> (0xe0 | (cp >> 12));
      out += static_cast<char> (0x80 | ((cp >> 6) & 0x3f));
      out += static_cast<char> (0x80 | (cp & 0x3f));
    }
  else if (cp < 0x110000)
    {
      out += static_cast<char> (0xf0 | (cp >> 18));
      out += static_cast<char> (0x80 | ((cp >> 12) & 0x3f));
      out += static_cast<char> (0x80 | ((cp >> 6) & 0x3f));
      out += static_cast<char> (0x80 | (cp & 0x3f));
    }
}

} // namespace

bool
is_uuid (std::string_view id)
{
  if (id.size () != 36)
    {
      return false;
    }
  for (std::size_t i = 0; i < id.size (); ++i)
    {
      if (i == 8 || i == 13 || i == 18 || i == 23)
        {
          if (id[i] != '-')
            {
              return false;
            }
        }
      else if (!is_lower_hex (id[i]))
        {
          return false;
        }
    }
  return true;
}

bool
is_shard_name (std::string_view name)
{
  return name.size () == 2 && is_lower_hex (name[0]) && is_lower_hex (name[1]);
}

bool
is_temp_name (std::string_view name)
{
  const auto dot = name.find ('.');
  if (dot == std::string_view::npos || name.size () < dot + 17)
    {
      return false;
    }
  const std::string_view what = name.substr (0, dot);
  const std::string_view random = name.substr (dot + 1, 16);
  const std::string_view rest = name.substr (dot + 17);
  return std::all_of (random.begin (), random.end (), is_lower_hex)
         && (what == "store-id"
                 ? rest.empty ()
                 : is_uuid (what)
                       && (rest == ".ini" || rest == ".a" || rest == ".b"));
}

std::string
shard (std::string_view id, int depth)
{
  if (depth <= 0 || id.size () != 36)
    {
      return {};
    }
  if (depth == 1)
    {
      return std::string (id.substr (34, 2)) + "/";
    }
  return std::string (id.substr (32, 2)) + "/"
         + std::string (id.substr (34, 2)) + "/";
}

std::string
encode_path (std::string_view path)
{
  static constexpr char HEX[] = "0123456789ABCDEF";
  std::string out;
  out.reserve (path.size ());
  for (const char c : path)
    {
      const auto u = static_cast<unsigned char> (c);
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
          || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_'
          || c == '~' || c == '/')
        {
          out += c;
        }
      else
        {
          out += '%';
          out += HEX[u >> 4];
          out += HEX[u & 0x0f];
        }
    }
  return out;
}

std::string
decode_percent (std::string_view text)
{
  std::string out;
  out.reserve (text.size ());
  for (std::size_t i = 0; i < text.size (); ++i)
    {
      if (text[i] == '%' && i + 2 < text.size ())
        {
          const int hi = hex_value (text[i + 1]);
          const int lo = hex_value (text[i + 2]);
          if (hi >= 0 && lo >= 0)
            {
              out += static_cast<char> (hi * 16 + lo);
              i += 2;
              continue;
            }
        }
      out += text[i];
    }
  return out;
}

std::string
href_path (std::string_view href)
{
  std::string_view s = trim (href);
  if (const auto scheme = s.find ("://"); scheme != std::string_view::npos)
    {
      const auto slash = s.find ('/', scheme + 3);
      s = slash == std::string_view::npos ? std::string_view ("/")
                                          : s.substr (slash);
    }
  if (const auto q = s.find_first_of ("?#"); q != std::string_view::npos)
    {
      s = s.substr (0, q);
    }
  std::string path = decode_percent (s);
  while (!path.empty () && path.back () == '/')
    {
      path.pop_back ();
    }
  return path;
}

std::string
last_segment (std::string_view path)
{
  const auto slash = path.rfind ('/');
  return std::string (
      slash == std::string_view::npos ? path : path.substr (slash + 1));
}

bool
valid_relative_path (std::string_view path)
{
  if (path.empty () || path.front () == '/'
      || path.find ('\\') != std::string_view::npos)
    {
      return false;
    }
  std::size_t start = 0;
  bool any = false;
  while (start <= path.size ())
    {
      auto end = path.find ('/', start);
      if (end == std::string_view::npos)
        {
          end = path.size ();
        }
      const std::string_view seg = path.substr (start, end - start);
      if (seg == "." || seg == "..")
        {
          return false;
        }
      if (!seg.empty ())
        {
          any = true;
        }
      else if (end != path.size ())
        {
          return false; // "a//b"
        }
      start = end + 1;
    }
  return any;
}

std::string
layout_text (const layout &l)
{
  return "[layout]\nformat = 1\ndepth = " + std::to_string (l.depth) + "\n"
         + (l.plain ? "" : "plain_bodies = no\n");
}

std::optional<layout>
parse_layout (std::string_view text)
{
  layout out;
  bool valid = false;
  bool in_layout = false;
  std::size_t start = 0;
  while (start < text.size ())
    {
      auto end = text.find ('\n', start);
      if (end == std::string_view::npos)
        {
          end = text.size ();
        }
      const std::string_view line = trim (text.substr (start, end - start));
      start = end + 1;
      if (line.empty () || line.front () == ';' || line.front () == '#')
        {
          continue;
        }
      if (line.front () == '[')
        {
          in_layout = line == "[layout]";
          continue;
        }
      const auto eq = line.find ('=');
      if (!in_layout || eq == std::string_view::npos)
        {
          continue;
        }
      const std::string_view key = trim (line.substr (0, eq));
      const std::string_view value = trim (line.substr (eq + 1));
      if (key == "format" && value != "1")
        {
          return std::nullopt;
        }
      if (key == "depth")
        {
          if (value != "0" && value != "1" && value != "2")
            {
              return std::nullopt;
            }
          out.depth = value[0] - '0';
          valid = true;
        }
      else if (key == "plain_bodies")
        {
          out.plain = value != "no";
        }
    }
  return valid ? std::optional<layout> (out) : std::nullopt;
}

std::string
decode_entities (std::string_view text)
{
  std::string out;
  out.reserve (text.size ());
  for (std::size_t i = 0; i < text.size (); ++i)
    {
      if (text[i] != '&')
        {
          out += text[i];
          continue;
        }
      const auto semi = text.find (';', i);
      if (semi == std::string_view::npos || semi - i > 10)
        {
          out += text[i];
          continue;
        }
      const std::string_view name = text.substr (i + 1, semi - i - 1);
      if (name == "amp")
        {
          out += '&';
        }
      else if (name == "lt")
        {
          out += '<';
        }
      else if (name == "gt")
        {
          out += '>';
        }
      else if (name == "quot")
        {
          out += '"';
        }
      else if (name == "apos")
        {
          out += '\'';
        }
      else if (name.size () > 1 && name[0] == '#')
        {
          const bool hex = name[1] == 'x' || name[1] == 'X';
          const std::string_view digits = name.substr (hex ? 2 : 1);
          unsigned long cp = 0;
          const auto r = std::from_chars (digits.data (),
                                          digits.data () + digits.size (), cp,
                                          hex ? 16 : 10);
          if (r.ec != std::errc () || r.ptr != digits.data () + digits.size ())
            {
              out += text[i];
              continue;
            }
          append_utf8 (out, cp);
        }
      else
        {
          out += text[i];
          continue;
        }
      i = semi;
    }
  return out;
}

multistatus_parser::multistatus_parser (std::function<bool (const entry &)> fn)
    : _fn (std::move (fn))
{
}

bool
multistatus_parser::feed (std::string_view data)
{
  if (_stopped || _broken)
    {
      return false;
    }
  _buffer.append (data);
  std::size_t pos = 0;
  while (pos < _buffer.size ())
    {
      const auto lt = _buffer.find ('<', pos);
      if (lt == std::string::npos)
        {
          _text.append (_buffer, pos, std::string::npos);
          pos = _buffer.size ();
          break;
        }
      _text.append (_buffer, pos, lt - pos);
      const std::string_view rest = std::string_view (_buffer).substr (lt);
      if (rest.size () < 9 && (rest.starts_with ("<!") || rest == "<"))
        {
          pos = lt; // Too short to tell a comment from CDATA yet.
          break;
        }
      std::size_t end = std::string::npos;
      if (rest.starts_with ("<!--"))
        {
          end = _buffer.find ("-->", lt + 4);
          if (end == std::string::npos)
            {
              pos = lt;
              break;
            }
          pos = end + 3;
          continue;
        }
      if (rest.starts_with ("<![CDATA["))
        {
          end = _buffer.find ("]]>", lt + 9);
          if (end == std::string::npos)
            {
              pos = lt;
              break;
            }
          // Escape it, since text is entity-decoded later.
          for (const char c :
               std::string_view (_buffer).substr (lt + 9, end - lt - 9))
            {
              if (c == '&')
                {
                  _text += "&amp;";
                }
              else
                {
                  _text += c;
                }
            }
          pos = end + 3;
          continue;
        }
      if (rest.starts_with ("<!"))
        {
          _broken = true; // DOCTYPE and other declarations are refused.
          return false;
        }
      if (rest.starts_with ("<?"))
        {
          end = _buffer.find ("?>", lt + 2);
          if (end == std::string::npos)
            {
              pos = lt;
              break;
            }
          pos = end + 2;
          continue;
        }
      end = _buffer.find ('>', lt);
      if (end == std::string::npos)
        {
          pos = lt;
          break;
        }
      pos = end + 1;
      if (!handle_tag (
              std::string_view (_buffer).substr (lt + 1, end - lt - 1)))
        {
          _buffer.clear ();
          return false;
        }
    }
  _buffer.erase (0, pos);
  if (_buffer.size () > MAX_PENDING || _text.size () > MAX_PENDING)
    {
      _broken = true;
      return false;
    }
  return true;
}

bool
multistatus_parser::handle_tag (std::string_view tag)
{
  const bool closing = !tag.empty () && tag.front () == '/';
  if (closing)
    {
      tag.remove_prefix (1);
    }
  const bool empty = !closing && !tag.empty () && tag.back () == '/';
  const auto name_end = tag.find_first_of (" \t\r\n/");
  const auto full = tag.substr (0, name_end);
  const auto name = full.substr (full.rfind (':') + 1);
  if (name.empty () || _complete || tag.find ('<') != std::string_view::npos)
    {
      _broken = true;
      return false;
    }

  if (closing)
    {
      if (_open.empty () || trim (tag) != _open.back ().name)
        {
          _broken = true;
          return false;
        }
    }
  else
    {
      if (_open.size () >= 64 || (_open.empty () && name != "multistatus")
          || (name == "response" && _path != "multistatus"))
        {
          _broken = true;
          return false;
        }
      _open.push_back ({ std::string (full), _path.size () });
      if (!_path.empty ())
        {
          _path += '/';
        }
      _path += name;
      _text.clear ();
      if (_path == "multistatus/response")
        {
          _entry = entry{};
        }
      else if (_path == "multistatus/response/propstat")
        {
          _props = entry{};
          _prop_ok = false;
        }
      else if (_path == "multistatus/response/propstat/prop/resourcetype")
        {
          _props.typed = true;
        }
      else if (_path
               == "multistatus/response/propstat/prop/resourcetype/collection")
        {
          _props.collection = true;
        }
      if (!empty)
        {
          return true;
        }
    }
  end_element ();
  _path.resize (_open.back ().parent);
  _open.pop_back ();
  _text.clear ();
  return !_stopped && !_broken;
}

void
multistatus_parser::end_element ()
{
  const std::string_view text = trim (_text);
  if (_path == "multistatus/response/href")
    {
      if (!_entry.href.empty () || text.empty ())
        {
          _broken = true;
          return;
        }
      _entry.href = decode_entities (text);
    }
  else if (_path == "multistatus/response/propstat/status"
           || _path == "multistatus/response/status")
    {
      const auto space = text.find (' ');
      if (space == std::string_view::npos)
        {
          _broken = true;
          return;
        }
      const auto code = trim (text.substr (space + 1));
      const bool ok
          = code.starts_with ("200") && (code.size () == 3 || code[3] == ' ');
      if (_path == "multistatus/response/status")
        {
          _broken = !ok;
        }
      else
        {
          _prop_ok = ok;
        }
    }
  else if (_path == "multistatus/response/propstat/prop/getcontentlength")
    {
      std::uint64_t n = 0;
      const auto r
          = std::from_chars (text.data (), text.data () + text.size (), n);
      if (r.ec == std::errc () && r.ptr == text.data () + text.size ()
          && !text.empty ())
        {
          _props.length = n;
        }
    }
  else if (_path == "multistatus/response/propstat/prop/getlastmodified")
    {
      _props.last_modified = decode_entities (text);
    }
  else if (_path == "multistatus/response/propstat")
    {
      // A server can return a separate 404 for an optional property
      // such as getcontentlength. Only the resource type is essential.
      if (_prop_ok)
        {
          if (_props.typed)
            {
              _entry.typed = true;
              _entry.collection = _props.collection;
            }
          if (_props.length)
            {
              _entry.length = _props.length;
            }
          if (!_props.last_modified.empty ())
            {
              _entry.last_modified = _props.last_modified;
            }
        }
    }
  else if (_path == "multistatus/response")
    {
      _seen_response = true;
      if (_entry.href.empty () || !_entry.typed)
        {
          _broken = true;
        }
      else if (!_fn (_entry))
        {
          _stopped = true;
        }
    }
  else if (_path == "multistatus")
    {
      // Even an empty collection has an entry of its own.
      _complete = _seen_response;
      _broken = !_complete;
    }
}

} // namespace lbdav
