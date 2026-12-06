#include "FormatCommand.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>

#include "Format.hpp"

namespace fs = std::filesystem;

namespace cfalsp {

const char * const formatUsage =
	"usage: cfa-lsp format [options] PATH...\n"
	"\n"
	"Formats Cforall files in place. Only whitespace changes: indentation,\n"
	"spacing between tokens, trailing whitespace, and the file ends with one\n"
	"newline. Tokens are never touched, so ?{}, ^?{}, with clauses and\n"
	"sout | x chains come through as written.\n"
	"\n"
	"A directory is searched recursively for .cfa and .hfa files, skipping\n"
	"hidden directories. A file named directly is formatted whatever its\n"
	"extension. A PATH of - reads stdin and writes the result to stdout.\n"
	"\n"
	"Options:\n"
	"  --check         Write nothing. List the files that would change and\n"
	"                  exit 1 if there are any.\n"
	"  --spaces N      Indent with N spaces per level (1 to 32). The default\n"
	"                  is one tab per level, with tabs 4 columns wide.\n"
	"  -h, --help      Show this help.\n"
	"\n"
	"Examples:\n"
	"  cfa-lsp format .               format every .cfa and .hfa under here\n"
	"  cfa-lsp format --check src     list the files under src that need it\n"
	"  cfa-lsp format - < a.cfa       print a.cfa formatted\n"
	"\n"
	"Exit status: 0 done, 1 --check found changes, 2 error.\n";

namespace {

std::optional<int> positive( const std::string & s ) {
	int v = 0;
	auto [p, ec] = std::from_chars( s.data(), s.data() + s.size(), v );
	if ( ec != std::errc() || p != s.data() + s.size() || v < 1 || v > 32 ) return std::nullopt;
	return v;
}

std::optional<std::string> slurp( const fs::path & p ) {
	std::ifstream f( p, std::ios::binary );
	if ( ! f ) return std::nullopt;
	std::ostringstream ss;
	ss << f.rdbuf();
	if ( f.bad() ) return std::nullopt;
	return ss.str();
}

// The .cfa and .hfa files under `dir`, sorted. Reports a failed walk on `err`.
std::vector<fs::path> sourcesUnder( const fs::path & dir, std::ostream & err, bool & failed ) {
	std::vector<fs::path> out;
	std::error_code ec;
	fs::recursive_directory_iterator it( dir, fs::directory_options::skip_permission_denied, ec ), end;
	for ( ; ! ec && it != end; it.increment( ec ) ) {
		std::error_code tec;
		std::string name = it->path().filename().string();
		if ( it->is_directory( tec ) ) {
			if ( name.starts_with( "." ) ) it.disable_recursion_pending();
			continue;
		}
		if ( ! it->is_regular_file( tec ) ) continue;
		std::string ext = it->path().extension().string();
		if ( ext == ".cfa" || ext == ".hfa" ) out.push_back( it->path().lexically_normal() );
	}
	if ( ec ) {
		err << "cfa-lsp format: " << dir.string() << ": " << ec.message() << "\n";
		failed = true;
	}
	std::sort( out.begin(), out.end() );
	return out;
}

} // namespace

int formatCommand( const std::vector<std::string> & args, std::istream & in, std::ostream & out, std::ostream & err ) {
	FormatOptions opts;
	opts.insertFinalNewline = true;
	opts.trimFinalNewlines = true;
	bool check = false;
	std::vector<std::string> paths;
	bool onlyPaths = false;
	for ( size_t i = 0; i < args.size(); i += 1 ) {
		const std::string & a = args[i];
		if ( onlyPaths || a == "-" || ! a.starts_with( "-" ) ) {
			paths.push_back( a );
		} else if ( a == "--" ) {
			onlyPaths = true;
		} else if ( a == "-h" || a == "--help" ) {
			out << formatUsage;
			return 0;
		} else if ( a == "--check" ) {
			check = true;
		} else if ( a == "--spaces" ) {
			std::optional<int> n = i + 1 < args.size() ? positive( args[i + 1] ) : std::nullopt;
			if ( ! n ) {
				err << "cfa-lsp format: " << a << " needs a number from 1 to 32\n";
				return 2;
			}
			i += 1;
			opts.tabSize = *n;
			opts.insertSpaces = true;
		} else {
			err << "cfa-lsp format: unknown option " << a << "\nRun 'cfa-lsp format --help' for the options.\n";
			return 2;
		}
	}
	if ( paths.empty() ) {
		err << "cfa-lsp format: no files given. To format everything under this directory:\n"
			   "  cfa-lsp format .\n"
			   "Run 'cfa-lsp format --help' for the options.\n";
		return 2;
	}

	bool failed = false, changed = false;
	auto one = [&]( const fs::path & p ) {
		std::optional<std::string> text = slurp( p );
		if ( ! text ) {
			err << "cfa-lsp format: " << p.string() << ": can't read\n";
			failed = true;
			return;
		}
		std::string formatted = formatText( *text, opts );
		if ( formatted == *text ) return;
		changed = true;
		if ( check ) {
			out << p.string() << "\n";
			return;
		}
		std::ofstream f( p, std::ios::binary | std::ios::trunc );
		f << formatted;
		f.close();
		if ( ! f ) {
			err << "cfa-lsp format: " << p.string() << ": can't write\n";
			failed = true;
		}
	};
	for ( const std::string & a : paths ) {
		if ( a == "-" ) {
			std::ostringstream ss;
			ss << in.rdbuf();
			std::string text = ss.str();
			std::string formatted = formatText( text, opts );
			if ( check ) {
				if ( formatted != text ) {
					out << "-\n";
					changed = true;
				}
			} else {
				out << formatted;
			}
			continue;
		}
		std::error_code ec;
		fs::file_status st = fs::status( a, ec );
		if ( ec || ! fs::exists( st ) ) {
			err << "cfa-lsp format: " << a << ": no such file or directory\n";
			failed = true;
		} else if ( fs::is_directory( st ) ) {
			for ( const fs::path & p : sourcesUnder( a, err, failed ) ) one( p );
		} else {
			one( a );
		}
	}
	if ( failed ) return 2;
	return check && changed ? 1 : 0;
}

} // namespace cfalsp
