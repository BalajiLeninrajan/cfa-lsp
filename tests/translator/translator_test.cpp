// Runs `cfa -E` and the forked translator (--lsp) on the fixtures in
// tests/fixtures/translator and checks the dump.
//
// Columns asserted here are taken from the fixture source, so they are only
// used on lines without indentation, macros or repeated spaces, where the
// preprocessed line and the original line agree.

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string env( const char * name ) {
	const char * value = std::getenv( name );
	return value ? value : "";
}

std::string quote( const std::string & s ) {
	std::string out = "'";
	for ( char c : s ) {
		if ( c == '\'' ) out += "'\\''";
		else out += c;
	}
	return out + "'";
}

std::string readFile( const fs::path & path ) {
	std::ifstream in( path, std::ios::binary );
	std::ostringstream buf;
	buf << in.rdbuf();
	return buf.str();
}

std::string findOnPath( const std::string & name ) {
	std::stringstream path( env( "PATH" ) );
	std::string dir;
	while ( std::getline( path, dir, ':' ) ) {
		fs::path cand = fs::path( dir ) / name;
		if ( ! dir.empty() && access( cand.c_str(), X_OK ) == 0 ) return cand.string();
	}
	return "";
}

struct Tools {
	std::string translator, cfa, prelude, fixtures, skip;
	std::string include;								// the installed libcfa headers, <prefix>/include
};

const Tools & tools() {
	static Tools t = [] {
		Tools t;
		t.translator = env( "CFA_LSP_TRANSLATOR" );
		t.cfa = env( "CFA" ).empty() ? findOnPath( "cfa" ) : env( "CFA" );
		std::string fixtures = env( "CFA_LSP_FIXTURES" );
		t.fixtures = fixtures.empty() ? "tests/fixtures" : fixtures;
		if ( t.translator.empty() || access( t.translator.c_str(), X_OK ) != 0 ) {
			t.skip = "translator not built (CFA_LSP_TRANSLATOR)";
			return t;
		}
		if ( t.cfa.empty() ) {
			t.skip = "cfa not found";
			return t;
		}
		// The installed driver lives in <prefix>/bin; the prelude in <prefix>/lib/cfa/<arch>-debug.
		std::error_code ec;
		fs::path prefix = fs::canonical( t.cfa, ec ).parent_path().parent_path();
		t.include = ( prefix / "include" ).string();
		t.prelude = env( "CFA_LSP_PRELUDE" );
		if ( t.prelude.empty() ) {
			for ( const char * arch : { "x64-debug", "arm64-debug", "x86-debug" } ) {
				fs::path dir = prefix / "lib" / "cfa" / arch;
				if ( fs::exists( dir / "prelude.cfa" ) ) {
					t.prelude = dir.string();
					break;
				}
			}
		}
		if ( t.prelude.empty() ) t.skip = "cfa prelude directory not found (CFA_LSP_PRELUDE)";
		return t;
	}();
	return t;
}

struct Run {
	std::string file;									// the fixture, absolute
	std::vector<std::string> lines;						// its original text, 1-based via line()
	std::vector<std::string> input;						// the preprocessed text the translator read
	json dump;
	int status = -1;
	std::string c;										// generated C, with --lsp-c-out

	const std::string & line( int n ) const {
		static const std::string none;
		return n >= 1 && n <= (int)lines.size() ? lines[n - 1] : none;
	}

	// 0-based column of the nth occurrence of `word` (as a whole identifier) on a line.
	int col( int n, const std::string & word, int nth = 0 ) const {
		const std::string & text = line( n );
		auto isId = []( char c ) { return isalnum( (unsigned char)c ) || c == '_'; };
		for ( size_t pos = text.find( word ); pos != std::string::npos; pos = text.find( word, pos + 1 ) ) {
			bool start = pos == 0 || ! isId( text[pos - 1] ) || ! isId( word[0] );
			bool end = pos + word.size() >= text.size() || ! isId( text[pos + word.size()] ) || ! isId( word.back() );
			if ( start && end && nth-- == 0 ) return (int)pos;
		}
		return -1;
	}
};

// Runs each fixture once (per withC, stop and skip). withC adds --lsp-c-out and keeps the generated C in Run::c; stop
// adds --lsp-stop-after-resolve; skip adds --lsp-skip-bodies for each of its directories.
const Run * run( const std::string & name, bool withC = false, bool stop = false, const std::vector<std::string> & skip = {} ) {
	static std::map<std::string, Run> runs;
	const Tools & t = tools();
	if ( ! t.skip.empty() ) {
		MESSAGE( "skipping: " << t.skip );
		return nullptr;
	}
	std::string key = name + ( withC ? ":c" : "" ) + ( stop ? ":stop" : "" );
	for ( const std::string & dir : skip ) key += ":skip=" + dir;
	auto found = runs.find( key );
	if ( found != runs.end() ) return &found->second;

	Run r;
	r.file = fs::absolute( fs::path( t.fixtures ) / "translator" / name ).lexically_normal().string();
	std::stringstream text( readFile( r.file ) );
	for ( std::string l; std::getline( text, l ); ) r.lines.push_back( l );

	std::string dirTemplate = ( fs::temp_directory_path() / "cfa-lsp-translator-XXXXXX" ).string();
	std::vector<char> buf( dirTemplate.begin(), dirTemplate.end() );
	buf.push_back( '\0' );
	const char * dir = mkdtemp( buf.data() );
	REQUIRE( dir );
	fs::path work( dir );

	std::string pre = t.cfa + " -E " + quote( r.file ) + " > " + quote( ( work / "in.i" ).string() ) + " 2> " + quote( ( work / "cpp.err" ).string() );
	REQUIRE_MESSAGE( std::system( pre.c_str() ) == 0, "cfa -E failed: " << readFile( work / "cpp.err" ) );
	std::stringstream input( readFile( work / "in.i" ) );
	for ( std::string l; std::getline( input, l ); ) r.input.push_back( l );

	std::string cmd = quote( t.translator ) + " --prelude-dir=" + quote( t.prelude )
		+ " --lsp " + quote( ( work / "out.json" ).string() ) + " --lsp-focus " + quote( r.file )
		+ ( withC ? " --lsp-c-out " + quote( ( work / "out.c" ).string() ) : std::string() )
		+ ( stop ? " --lsp-stop-after-resolve" : "" );
	for ( const std::string & dir : skip ) cmd += " --lsp-skip-bodies " + quote( dir );
	cmd += " " + quote( ( work / "in.i" ).string() ) + " > " + quote( ( work / "translator.err" ).string() ) + " 2>&1";
	int rc = std::system( cmd.c_str() );
	r.status = WIFEXITED( rc ) ? WEXITSTATUS( rc ) : -1;
	INFO( readFile( work / "translator.err" ) );
	REQUIRE( r.status == 0 );
	r.dump = json::parse( readFile( work / "out.json" ) );
	if ( withC && fs::exists( work / "out.c" ) ) r.c = readFile( work / "out.c" );
	fs::remove_all( work );
	return &runs.emplace( key, std::move( r ) ).first->second;
}

const json * declById( const Run & r, int id ) {
	const json & decls = r.dump["decls"];
	if ( id < 0 || id >= (int)decls.size() ) return nullptr;
	return &decls[id];
}

// The reference whose range covers (line, col) in the fixture.
const json * refAt( const Run & r, int line, int col ) {
	for ( const json & ref : r.dump["refs"] ) {
		if ( ref["file"] == r.file && ref["line"] == line && ref["col"].get<int>() <= col && col < ref["endCol"].get<int>() ) return &ref;
	}
	return nullptr;
}

std::vector<const json *> declsNamed( const Run & r, const std::string & name ) {
	std::vector<const json *> out;
	for ( const json & d : r.dump["decls"] ) {
		if ( d["name"] == name ) out.push_back( &d );
	}
	return out;
}

const json * declAt( const Run & r, const std::string & name, int line ) {
	for ( const json * d : declsNamed( r, name ) ) {
		if ( (*d)["file"] == r.file && (*d)["nameRange"]["line"] == line ) return d;
	}
	return nullptr;
}

// The refs on a line of the fixture, with their targets, for failure messages.
std::string refsOn( const Run & r, int line ) {
	std::string out;
	for ( const json & ref : r.dump["refs"] ) {
		if ( ref["file"] != r.file || ref["line"] != line ) continue;
		const json * d = declById( r, ref["decl"] );
		out += "\n  " + std::to_string( ref["col"].get<int>() ) + "-" + std::to_string( ref["endCol"].get<int>() ) + " "
			+ ref["role"].get<std::string>() + " -> " + ( d ? (*d)["name"].get<std::string>() + " at "
			+ (*d)["file"].get<std::string>() + ":" + std::to_string( (*d)["nameRange"]["line"].get<int>() ) : "?" );
	}
	return out.empty() ? " none" : out;
}

// The reference at the nth `word` on `line` resolves to the declaration of `word` whose name is on `declLine`
// (at the nth occurrence of the name there), with the given role.
void expectRef( const Run & r, int line, const std::string & word, int declLine, const char * role = nullptr,
		int nth = 0, int declNth = 0, const std::string & declName = "" ) {
	std::string name = declName.empty() ? word : declName;
	int col = r.col( line, word, nth );
	INFO( "ref " << word << " at " << line << ":" << col << ": " << r.line( line ) );
	INFO( "refs on the line:" << refsOn( r, line ) );
	REQUIRE( col >= 0 );
	const json * ref = refAt( r, line, col );
	REQUIRE( ref );
	CHECK( (*ref)["col"] == col );
	CHECK( (*ref)["endCol"] == col + (int)word.size() );
	if ( role ) CHECK( (*ref)["role"] == role );
	const json * decl = declById( r, (*ref)["decl"] );
	REQUIRE( decl );
	INFO( "decl " << decl->dump() );
	CHECK( (*decl)["name"] == name );
	CHECK( (*decl)["file"] == r.file );
	CHECK( (*decl)["nameRange"]["line"] == declLine );
	CHECK( (*decl)["nameRange"]["col"] == r.col( declLine, name, declNth ) );
}

const json * diagnosticOn( const Run & r, int line, const std::string & severity ) {
	for ( const json & d : r.dump["diagnostics"] ) {
		if ( d["line"] == line && d["severity"] == severity && d["file"] == r.file ) return &d;
	}
	return nullptr;
}

// What a ref to a declaration named `name` can spell: the name, the name after ?` for a postfix call (v`len), or the
// operator of an operator call (+ for ?+?, ++ for ?++, [ for ?[?], { for ?{}).
std::set<std::string> refSpellings( const std::string & name ) {
	std::set<std::string> out = { name };
	if ( name.rfind( "?`", 0 ) == 0 ) out.insert( name.substr( 2 ) );
	if ( name == "?[?]" ) out.insert( "[" );
	else if ( name == "?()" ) out.insert( "(" );
	else if ( name == "?{}" ) out.insert( "{" );
	else if ( name.size() >= 3 && name.front() == '?' && name.back() == '?' ) out.insert( name.substr( 1, name.size() - 2 ) );
	else if ( name.size() >= 2 && name.back() == '?' ) out.insert( name.substr( 0, name.size() - 1 ) );
	else if ( name.size() >= 2 && name.front() == '?' ) out.insert( name.substr( 1 ) );
	return out;
}

// Invariants of every dump: unique ids, refs to present non-generated decls, refs in the focus file.
void checkInvariants( const Run & r ) {
	const json & decls = r.dump["decls"];
	for ( size_t i = 0; i < decls.size(); i += 1 ) {
		REQUIRE( decls[i]["id"] == (int)i );
	}
	for ( const json & ref : r.dump["refs"] ) {
		int id = ref["decl"];
		REQUIRE( id >= 0 );
		REQUIRE( id < (int)decls.size() );
		CHECK_FALSE( decls[id]["generated"].get<bool>() );
		CHECK( ref["file"] == r.file );
		std::string role = ref["role"];
		CHECK( std::set<std::string>{ "read", "call", "member", "type", "with" }.count( role ) );
		// A ref is a token the translator read, so it has its line in the input, and the text there spells the
		// declaration's name. Blanks inside the range are left out, as the translator does, so "?{ }" spells ?{}.
		INFO( "ref " << ref.dump() );
		INFO( "decl " << decls[id].dump() );
		REQUIRE( ref.contains( "pline" ) );
		CHECK( ref["endPline"] == ref["pline"] );
		CHECK( ref["endLine"] == ref["line"] );
		int pline = ref["pline"];
		REQUIRE( pline >= 1 );
		REQUIRE( pline <= (int)r.input.size() );
		const std::string & text = r.input[pline - 1];
		INFO( "input line " << pline << ": " << text );
		CHECK( ( text.empty() || text[0] != '#' ) );
		int col = ref["col"], endCol = ref["endCol"];
		REQUIRE( 0 <= col );
		REQUIRE( col < endCol );
		REQUIRE( endCol <= (int)text.size() );
		std::string word;
		for ( char c : text.substr( col, endCol - col ) ) {
			if ( c != ' ' && c != '\t' ) word += c;
		}
		CHECK_MESSAGE( refSpellings( decls[id]["name"] ).count( word ), "the ref spells " << word );
	}
	for ( const json & d : decls ) {
		for ( const char * link : { "parent", "typeDecl" } ) {
			if ( ! d[link].is_null() ) CHECK( d[link].get<int>() < (int)decls.size() );
		}
	}
	for ( const json & s : r.dump["scopes"] ) {
		for ( const json & id : s["decls"] ) CHECK( id.get<int>() < (int)decls.size() );
		if ( ! s["parent"].is_null() ) CHECK( s["parent"].get<int>() < (int)r.dump["scopes"].size() );
	}
}

// One translator run on `text` as if it were the file `path`, the way the server runs it: the text goes to a temp
// file whose first line is a line marker naming `path`. Uses no doctest macros, so threads can call it.
struct Translation {
	bool preprocessed = false;							// false: cfa -E failed and the translator did not run
	int status = -1;									// exit status, or -1 when killed by a signal
	int signal = 0;
	std::string dump, err;
};

// `vars` (VAR=value ...) go in the translator's environment.
Translation translateText( const std::string & path, const std::string & text, const std::string & vars = "" ) {
	const Tools & t = tools();
	Translation out;
	std::string dirTemplate = ( fs::temp_directory_path() / "cfa-lsp-translator-XXXXXX" ).string();
	std::vector<char> buf( dirTemplate.begin(), dirTemplate.end() );
	buf.push_back( '\0' );
	if ( ! mkdtemp( buf.data() ) ) {
		out.err = "mkdtemp failed";
		return out;
	}
	fs::path work( buf.data() );
	std::ofstream( work / "in.cfa", std::ios::binary ) << "# 1 \"" << path << "\"\n" << text;
	std::string pre = quote( t.cfa ) + " -E -I " + quote( fs::path( path ).parent_path().string() ) + " "
		+ quote( ( work / "in.cfa" ).string() ) + " > " + quote( ( work / "in.i" ).string() ) + " 2> "
		+ quote( ( work / "cpp.err" ).string() );
	out.preprocessed = std::system( pre.c_str() ) == 0;
	if ( out.preprocessed ) {
		std::string cmd = vars + ( vars.empty() ? "" : " " ) + quote( t.translator ) + " --prelude-dir=" + quote( t.prelude )
			+ " --lsp " + quote( ( work / "out.json" ).string() ) + " --lsp-focus " + quote( path )
			+ " -Wall -Wextra"							// the server's default flags
			+ " " + quote( ( work / "in.i" ).string() ) + " > " + quote( ( work / "translator.err" ).string() ) + " 2>&1";
		int rc = std::system( cmd.c_str() );
		if ( WIFEXITED( rc ) && WEXITSTATUS( rc ) < 128 ) {
			out.status = WEXITSTATUS( rc );
		} else {										// the shell reports a killed child as 128 + signal
			out.signal = WIFSIGNALED( rc ) ? WTERMSIG( rc ) : WEXITSTATUS( rc ) - 128;
		}
		out.dump = readFile( work / "out.json" );
		out.err = readFile( work / "translator.err" );
	} else {
		out.err = readFile( work / "cpp.err" );
	}
	std::error_code ec;
	fs::remove_all( work, ec );
	return out;
}

// The diagnostics whose message starts with `prefix`.
std::vector<json> diagnosticsStarting( const json & dump, const std::string & prefix ) {
	std::vector<json> out;
	if ( ! dump.is_object() || ! dump.contains( "diagnostics" ) || ! dump["diagnostics"].is_array() ) return out;
	for ( const json & d : dump["diagnostics"] ) {
		if ( d.is_object() && d.contains( "message" ) && d["message"].is_string()
				&& d["message"].get<std::string>().rfind( prefix, 0 ) == 0 ) out.push_back( d );
	}
	return out;
}

// What is wrong with a dump, or "" if it has the shape docs/dump-format.md gives.
std::string dumpProblem( const std::string & text ) {
	json dump = json::parse( text, nullptr, false );
	if ( dump.is_discarded() ) return text.empty() ? "empty dump" : "dump is not valid JSON";
	if ( ! dump.is_object() || ! dump.contains( "format" ) || dump["format"] != 1 ) return "no format 1";
	if ( ! dump.contains( "complete" ) || ! dump["complete"].is_boolean() ) return "no complete flag";
	for ( const char * key : { "diagnostics", "decls", "refs", "exprs", "scopes" } ) {
		if ( ! dump.contains( key ) || ! dump[key].is_array() ) return std::string( "no " ) + key + " array";
	}
	auto internal = diagnosticsStarting( dump, "internal translator error" );
	if ( ! internal.empty() ) return internal.front()["message"].get<std::string>();
	return "";
}

// The first few lines of a translator's output, for failure messages.
std::string head( const std::string & text, size_t lines = 6 ) {
	size_t pos = 0;
	for ( size_t i = 0; i < lines && pos != std::string::npos; i += 1 ) {
		pos = text.find( '\n', pos );
		if ( pos != std::string::npos ) pos += 1;
	}
	return text.substr( 0, pos );
}

} // namespace

TEST_CASE( "translator: overloads, including on return type and variables" ) {
	const Run * r = run( "overload.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	CHECK( r->dump["diagnostics"].empty() );
	expectRef( *r, 10, "f", 2, "call" );				// int f( int )
	expectRef( *r, 11, "f", 3, "call" );				// double f( double )
	expectRef( *r, 12, "g", 4, "call" );				// int g(), chosen by the return type
	expectRef( *r, 13, "g", 5, "call" );				// double g()
	expectRef( *r, 14, "v", 7, "read" );				// double v
	expectRef( *r, 15, "v", 6, "read" );				// int v
	expectRef( *r, 16, "a", 10 );
	const json * f = declAt( *r, "f", 3 );
	REQUIRE( f );
	CHECK( (*f)["kind"] == "function" );
	CHECK( (*f)["params"] == json::array( { "x" } ) );
	CHECK( (*f)["signature"].get<std::string>().find( "double f(" ) != std::string::npos );
	CHECK_FALSE( (*f)["body"].is_null() );
	// An explicit cast is an expression covering the whole cast.
	bool cast = false;
	for ( const json & e : r->dump["exprs"] ) {
		if ( e["line"] == 16 && e["col"] == r->col( 16, "(int)" ) ) {
			cast = true;
			CHECK( e["type"] == "int" );
			CHECK( e["endCol"] == (int)r->line( 16 ).size() - 1 );
		}
	}
	CHECK( cast );
}

TEST_CASE( "translator: forall functions and traits" ) {
	const Run * r = run( "forall.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	expectRef( *r, 11, "twice", 6, "call" );
	expectRef( *r, 12, "twice", 6, "call" );
	expectRef( *r, 13, "self", 8, "call" );
	expectRef( *r, 6, "addable", 2, "type" );			// trait use in the assertion
	expectRef( *r, 6, "T", 6, "type", 2 );				// return type T is the forall's T
	const json * trait = declAt( *r, "addable", 2 );
	REQUIRE( trait );
	CHECK( (*trait)["kind"] == "trait" );
	const json * t = declAt( *r, "T", 6 );
	REQUIRE( t );
	CHECK( (*t)["kind"] == "typeParam" );
	CHECK( (*t)["local"] == true );
}

TEST_CASE( "translator: members, references and with clauses" ) {
	const Run * r = run( "members.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	expectRef( *r, 5, "x", 2, "with" );				// field found through with( p )
	expectRef( *r, 5, "dx", 4, "read" );
	expectRef( *r, 6, "y", 2, "with" );
	expectRef( *r, 4, "p", 4, "read", 1 );			// the with clause names the parameter
	expectRef( *r, 4, "Point", 2, "type" );
	expectRef( *r, 9, "x", 2, "member" );				// pp->x
	expectRef( *r, 9, "pp", 9, "read", 1 );
	expectRef( *r, 14, "x", 2, "member" );				// r.x through a reference
	expectRef( *r, 14, "r", 13, "read" );
	expectRef( *r, 16, "y", 2, "member" );
	expectRef( *r, 17, "ri", 16, "read" );
	expectRef( *r, 15, "shift", 4, "call" );

	const json * x = declAt( *r, "x", 2 );
	REQUIRE( x );
	CHECK( (*x)["kind"] == "field" );
	const json * point = declAt( *r, "Point", 2 );
	REQUIRE( point );
	CHECK( (*x)["parent"] == (*point)["id"] );
	CHECK( (*point)["kind"] == "struct" );
	CHECK_FALSE( (*point)["body"].is_null() );

	// typeDecl strips the reference down to the struct.
	const json * rr = declAt( *r, "r", 13 );
	REQUIRE( rr );
	CHECK( (*rr)["typeDecl"] == (*point)["id"] );
	const json * pp = declAt( *r, "pp", 9 );
	REQUIRE( pp );
	CHECK( (*pp)["kind"] == "parameter" );
	CHECK( (*pp)["typeDecl"] == (*point)["id"] );

	// The body of shift is a scope holding its parameters.
	const json * p = declAt( *r, "p", 4 );
	REQUIRE( p );
	bool found = false;
	for ( const json & s : r->dump["scopes"] ) {
		if ( s["line"] == 4 && s["endLine"] == 7 ) {
			found = true;
			CHECK( s["decls"].size() == 2 );
			CHECK( s["decls"][0] == (*p)["id"] );
		}
	}
	CHECK( found );

	// Hover data: the expression r.x has type int.
	bool expr = false;
	for ( const json & e : r->dump["exprs"] ) {
		if ( e["line"] == 14 && e["col"] == r->col( 14, "x" ) ) {
			expr = true;
			CHECK( e["type"].get<std::string>().find( "int" ) != std::string::npos );
		}
	}
	CHECK( expr );
}

TEST_CASE( "translator: generic types and typedefs" ) {
	const Run * r = run( "generic.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	expectRef( *r, 9, "Box", 2, "type" );
	expectRef( *r, 10, "IntBox", 6, "type" );
	expectRef( *r, 11, "get", 4, "call" );
	expectRef( *r, 12, "item", 2, "member" );
	expectRef( *r, 4, "item", 2, "member" );
	const json * b = declAt( *r, "b", 9 );
	const json * box = declAt( *r, "Box", 2 );
	REQUIRE( b );
	REQUIRE( box );
	CHECK( (*b)["typeDecl"] == (*box)["id"] );
	const json * intbox = declAt( *r, "IntBox", 6 );
	REQUIRE( intbox );
	CHECK( (*intbox)["kind"] == "typedef" );
}

TEST_CASE( "translator: coroutines, monitors and threads" ) {
	const Run * r = run( "concurrency.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	CHECK( r->dump["diagnostics"].empty() );
	const json * gen = declAt( *r, "Gen", 6 );
	const json * account = declAt( *r, "Account", 14 );
	const json * worker = declAt( *r, "Worker", 18 );
	REQUIRE( gen );
	REQUIRE( account );
	REQUIRE( worker );
	CHECK( (*gen)["kind"] == "coroutine" );
	CHECK( (*account)["kind"] == "monitor" );
	CHECK( (*worker)["kind"] == "thread" );
	expectRef( *r, 8, "Gen", 6, "type" );
	expectRef( *r, 12, "value", 6, "member" );
	expectRef( *r, 16, "balance", 14, "member" );
	expectRef( *r, 24, "next", 12, "call" );
	expectRef( *r, 24, "gen", 23, "read" );
	expectRef( *r, 26, "deposit", 16, "call" );
	expectRef( *r, 26, "acc", 25, "read" );
	expectRef( *r, 27, "Worker", 18, "type" );
	// Desugaring adds declarations (e.g. the coroutine's main wrappers, monitor guards) at user locations;
	// none of them may be referenced or appear as user declarations.
	for ( const json & d : r->dump["decls"] ) {
		if ( d["file"] != r->file || d["generated"].get<bool>() ) continue;
		std::string name = d["name"];
		CHECK_MESSAGE( name.rfind( "__", 0 ) != 0, "generated name dumped as a user declaration: " << d.dump() );
	}
	// Only the two user mains are functions named main besides int main.
	int mains = 0;
	for ( const json * d : declsNamed( *r, "main" ) ) {
		if ( (*d)["file"] == r->file && ! (*d)["generated"].get<bool>() ) mains += 1;
	}
	CHECK( mains == 3 );
}

TEST_CASE( "translator: exceptions" ) {
	const Run * r = run( "exceptions.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	CHECK( r->dump["diagnostics"].empty() );
	const json * oops = declAt( *r, "Oops", 2 );
	REQUIRE( oops );
	CHECK( (*oops)["kind"] == "exception" );
	expectRef( *r, 16, "risky", 5, "call" );
	expectRef( *r, 18, "code", 14, "read" );
	expectRef( *r, 18, "code", 2, "member", 1 );		// e->code
	expectRef( *r, 18, "e", 17, "read" );
	expectRef( *r, 21, "gentle", 9, "call" );
	expectRef( *r, 3, "Oops", 2, "type" );
	// The handler's declaration is in the handler's block.
	const json * e = declAt( *r, "e", 17 );
	REQUIRE( e );
	bool inHandler = false;
	for ( const json & s : r->dump["scopes"] ) {
		for ( const json & id : s["decls"] ) {
			if ( id == (*e)["id"] ) inHandler = s["line"] == 17 && s["endLine"] == 19;
		}
	}
	CHECK( inHandler );
}

TEST_CASE( "translator: macros and irregular spacing (lines only)" ) {
	const Run * r = run( "macros.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	bool call = false, square = false, positive = false;
	for ( const json & ref : r->dump["refs"] ) {
		const json * d = declById( *r, ref["decl"] );
		if ( ref["line"] == 11 && (*d)["name"] == "square_it" ) {
			call = true;
			CHECK( (*d)["nameRange"]["line"] == 5 );
		}
		if ( ref["line"] == 12 && (*d)["name"] == "spaced" ) square = true;
		if ( ref["line"] == 13 && (*d)["name"] == "positive" ) {
			positive = true;
			CHECK( (*d)["nameRange"]["line"] == 8 );
		}
	}
	CHECK( call );
	CHECK( square );
	CHECK( positive );
	CHECK( declAt( *r, "spaced", 11 ) );
	CHECK( declAt( *r, "tabbed", 12 ) );
	// cpp splits line 8 around the expansion of bool; the name is in the second piece, and pline says which.
	const json * p = declAt( *r, "positive", 8 );
	REQUIRE( p );
	CHECK_FALSE( (*p)["generated"].get<bool>() );
	const json & name = (*p)["nameRange"];
	REQUIRE( name.contains( "pline" ) );
	int pline = name["pline"];
	REQUIRE( pline >= 1 );
	REQUIRE( pline <= (int)r->input.size() );
	CHECK( r->input[pline - 1].substr( name["col"].get<int>(), 8 ) == "positive" );
	CHECK( name["endPline"] == pline );
	// The whole declaration starts on the first piece, with bool.
	REQUIRE( p->contains( "pline" ) );
	CHECK( (*p)["pline"].get<int>() < pline );
	CHECK( (*p)["endPline"].get<int>() >= pline );
}

TEST_CASE( "translator: a header included twice and a #line give a second copy of a line" ) {
	const Run * r = run( "line_markers.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	INFO( "diagnostics: " << r->dump["diagnostics"].dump() );
	CHECK( r->dump["complete"] == true );
	auto inHeader = []( const json & d ) {
		std::string file = d["file"];
		return file.size() > 8 && file.compare( file.size() - 8, 8, "/twice.h" ) == 0;
	};
	// Each copy of twice.h declares its own name on line 2, so the second name is spelled only in the second copy.
	// The translator keeps both copies and finds each name in its own by pline.
	std::map<std::string, const json *> header;
	for ( const char * name : { "alpha", "alpha_again" } ) {
		for ( const json * d : declsNamed( *r, name ) ) {
			if ( inHeader( *d ) ) header[name] = d;
		}
	}
	REQUIRE( header.size() == 2 );
	for ( const auto & [name, d] : header ) {
		CAPTURE( name );
		INFO( "decl " << d->dump() );
		const json & range = (*d)["nameRange"];
		CHECK_FALSE( (*d)["generated"].get<bool>() );
		CHECK( range["line"] == 2 );
		REQUIRE( range.contains( "pline" ) );
		int pline = range["pline"];
		REQUIRE( pline >= 1 );
		REQUIRE( pline <= (int)r->input.size() );
		CHECK( r->input[pline - 1].substr( range["col"].get<int>(), name.size() ) == name );
		// main uses both, on the line the #line numbers 10.
		bool used = false;
		for ( const json & ref : r->dump["refs"] ) {
			if ( ref["line"] == 10 && ref["decl"] == (*d)["id"] ) used = true;
		}
		CHECK_MESSAGE( used, "refs on line 10:" << refsOn( *r, 10 ) );
	}
	CHECK( header["alpha"]->at( "nameRange" )["pline"] < header["alpha_again"]->at( "nameRange" )["pline"] );

	// `#line 8` repeats line 8 with no switch to or from a system header, so the line after it is a second copy of
	// line 8, not a second piece of the first. The first copy has a + after the column where `first` ends in the
	// second, so the + of `first + second` on the next line is only the one operator in between when the
	// translator looks in the second copy alone.
	const json * first = nullptr;
	for ( const json * d : declsNamed( *r, "first" ) ) {
		if ( (*d)["file"] == r->file ) first = d;
	}
	REQUIRE( first );
	CHECK( (*first)["nameRange"]["line"] == 8 );
	const json * use = nullptr;
	for ( const json & ref : r->dump["refs"] ) {
		if ( ref["line"] == 8 && ref["decl"] == (*first)["id"] ) use = &ref;
	}
	INFO( "refs on line 8:" << refsOn( *r, 8 ) );
	REQUIRE( use );
	CHECK( (*use)["pline"].get<int>() > (*first)["nameRange"]["pline"].get<int>() );
	INFO( "refs on line 9:" << refsOn( *r, 9 ) );
	const json * plus = refAt( *r, 9, 0 );
	REQUIRE( plus );
	CHECK( (*plus)["endCol"] == 1 );
	const json * add = declById( *r, (*plus)["decl"] );
	REQUIRE( add );
	CHECK( (*add)["name"] == "?+?" );
}

TEST_CASE( "translator: syntax error" ) {
	const Run * r = run( "parse_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	const json * d = diagnosticOn( *r, 5, "error" );
	REQUIRE( d );
	CHECK( (*d)["col"] == r->col( 5, ";" ) );
	CHECK( (*d)["endCol"] == r->col( 5, ";" ) + 1 );
	CHECK( (*d)["message"].get<std::string>().find( "syntax error" ) != std::string::npos );
	// The parser skips the broken statement and the rest is translated, but only the syntax error is reported:
	// `y` is undeclared now, and that is not worth an error.
	CHECK( r->dump["diagnostics"].size() == 1 );
	CHECK( declAt( *r, "ok", 2 ) );
	CHECK( declAt( *r, "main", 4 ) );
	expectRef( *r, 2, "x", 2, "read", 1 );
}

TEST_CASE( "translator: the parser recovers from syntax errors in statements and declarations" ) {
	const Run * r = run( "recovery.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	std::set<int> lines;
	for ( const json & d : r->dump["diagnostics"] ) {
		CHECK( d["severity"] == "error" );
		lines.insert( d["line"].get<int>() );
	}
	// A broken declarator, a broken initializer at file scope and in a block, `r.` with the next line, and
	// adjacent identifiers. Nothing from the passes after parsing.
	CHECK( lines == std::set<int>{ 4, 5, 8, 10, 11 } );
	const json * adjacent = diagnosticOn( *r, 11, "error" );
	REQUIRE( adjacent );
	CHECK( (*adjacent)["message"].get<std::string>().find( "adjacent identifiers" ) != std::string::npos );

	// What parsed is declared and resolved, before and after the errors.
	CHECK( declAt( *r, "Rect", 2 ) );
	CHECK( declAt( *r, "area", 3 ) );
	CHECK( declAt( *r, "main", 6 ) );
	CHECK( declAt( *r, "r", 7 ) );
	CHECK( declAt( *r, "a", 10 ) );
	CHECK( declAt( *r, "after", 14 ) );
	CHECK_FALSE( declAt( *r, "broken", 4 ) );
	CHECK_FALSE( declAt( *r, "g", 5 ) );
	CHECK_FALSE( declAt( *r, "y", 8 ) );
	expectRef( *r, 7, "Rect", 2, "type" );
	expectRef( *r, 10, "area", 3, "call" );
	expectRef( *r, 10, "r", 7, "read" );
	expectRef( *r, 12, "a", 10, "read" );
	expectRef( *r, 14, "area", 3, "call" );
	expectRef( *r, 14, "r", 14, "read", 1 );
}

TEST_CASE( "translator: braces left open are closed at the end of the file" ) {
	const Run * r = run( "unclosed.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	// The `if` takes main's closing brace, so main's own '{' is the one left open, and `after` is parsed as a
	// function nested in main. The lexer closes main at the end of the file and reports its '{'.
	REQUIRE( r->dump["diagnostics"].size() == 1 );
	const json * d = diagnosticOn( *r, 3, "error" );
	REQUIRE( d );
	CHECK( (*d)["col"] == r->col( 3, "{" ) );
	CHECK( (*d)["message"].get<std::string>().find( "no matching" ) != std::string::npos );
	CHECK( declAt( *r, "first", 2 ) );
	CHECK( declAt( *r, "main", 3 ) );
	CHECK( declAt( *r, "y", 5 ) );
	CHECK( declAt( *r, "after", 7 ) );
	expectRef( *r, 4, "first", 2, "call" );
	expectRef( *r, 5, "first", 2, "call" );
	expectRef( *r, 7, "first", 2, "call" );
	expectRef( *r, 7, "z", 7, "read", 1 );
}

TEST_CASE( "translator: a type error keeps the rest of the dump" ) {
	const Run * r = run( "type_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	const json * d = diagnosticOn( *r, 9, "error" );
	REQUIRE( d );
	CHECK( (*d)["message"].get<std::string>().find( "No alternatives" ) != std::string::npos );
	CHECK( (*d)["col"] == r->col( 9, "nope" ) );
	// The statements around the error are still resolved.
	expectRef( *r, 8, "good", 4, "call" );
	expectRef( *r, 12, "good", 4, "call" );
	expectRef( *r, 12, "bad", 6, "call" );
	expectRef( *r, 7, "S", 2, "type" );
}

TEST_CASE( "translator: errors from checking passes and warnings" ) {
	const Run * r = run( "check_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	const json * d = diagnosticOn( *r, 3, "error" );
	REQUIRE( d );
	CHECK( (*d)["message"].get<std::string>().find( "returns no values" ) != std::string::npos );
	CHECK( (*d)["col"] == 0 );
	// The check does not stop translation, so the file is still resolved.
	expectRef( *r, 9, "noreturn_value", 2, "call" );
	const json * w = diagnosticOn( *r, 8, "warning" );
	REQUIRE( w );
	CHECK( (*w)["message"].get<std::string>().find( "self assignment" ) != std::string::npos );
	CHECK( (*w)["col"] == 0 );
	CHECK( (*w)["endCol"] == 5 );					// x = x
	CHECK( r->dump["complete"] == true );			// the check does not make the AST incomplete
}

TEST_CASE( "translator: an error before Resolve still gives a dump" ) {
	const Run * r = run( "prepass_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	const json * d = diagnosticOn( *r, 3, "error" );
	REQUIRE( d );
	CHECK( (*d)["message"].get<std::string>().find( "undeclared trait nosuch" ) != std::string::npos );
	CHECK( (*d)["col"] == r->col( 3, "nosuch" ) );
	CHECK( (*d)["endCol"] == r->col( 3, "nosuch" ) + 6 );
	// Declarations come from the partly validated AST.
	CHECK( declAt( *r, "S", 2 ) );
	CHECK( declAt( *r, "g", 4 ) );
}

TEST_CASE( "translator: --lsp-c-out also generates C" ) {
	const Run * r = run( "overload.cfa", true );
	if ( ! r ) return;
	CHECK( r->dump["complete"] == true );
	CHECK( r->c.find( "main" ) != std::string::npos );
	// The dump is the same with or without code generation.
	const Run * plain = run( "overload.cfa" );
	REQUIRE( plain );
	CHECK( plain->dump["refs"] == r->dump["refs"] );
}

TEST_CASE( "translator: readable types, system typedefs and failed declarations" ) {
	const Run * r = run( "readable.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == false );
	// Only the failing initializer is an error; the later use of `bad` is not.
	REQUIRE( r->dump["diagnostics"].size() == 1 );
	CHECK( r->dump["diagnostics"][0]["line"] == 10 );
	expectRef( *r, 11, "bad", 10, "read" );

	const json * pick = declAt( *r, "pick", 3 );
	REQUIRE( pick );
	CHECK( (*pick)["signature"] == "forall( T ) T pick( T a, T b )" );
	CHECK( (*pick)["type"] == "T (T, T)" );
	const json * same = declAt( *r, "same", 4 );
	REQUIRE( same );
	CHECK( (*same)["signature"] == "forall( U & ) U & same( U &u )" );
	const json * t = declAt( *r, "T", 3 );
	REQUIRE( t );
	CHECK( (*t)["signature"] == "T" );
	const json * big = declAt( *r, "big", 9 );
	REQUIRE( big );
	CHECK( (*big)["type"] == "long" );
	const json * one = declAt( *r, "ONE", 5 );
	REQUIRE( one );
	CHECK( (*one)["type"].get<std::string>().find( "(anonymous)" ) != std::string::npos );

	// Typedefs from system headers are dumped, and their uses are refs.
	for ( auto [line, name] : { std::pair{ 7, "FILE" }, std::pair{ 8, "size_t" } } ) {
		const json * ref = refAt( *r, line, 0 );
		REQUIRE( ref );
		CHECK( (*ref)["role"] == "type" );
		const json * decl = declById( *r, (*ref)["decl"] );
		REQUIRE( decl );
		CHECK( (*decl)["name"] == name );
		CHECK( (*decl)["kind"] == "typedef" );
		CHECK( (*decl)["local"] == false );
	}
}

namespace {

const json * scopeAt( const Run & r, int line, int col ) {
	for ( const json & s : r.dump["scopes"] ) {
		if ( s["line"] == line && s["col"] == col ) return &s;
	}
	return nullptr;
}

bool scopeHas( const json & scope, const json & decl ) {
	for ( const json & id : scope["decls"] ) if ( id == decl["id"] ) return true;
	return false;
}

} // namespace

TEST_CASE( "translator: names moved into generated code by desugaring are refs" ) {
	const Run * r = run( "desugar.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	CHECK( r->dump["diagnostics"].empty() );
	expectRef( *r, 2, "b", 2, "read", 1 );				// return [ b, a ];
	expectRef( *r, 2, "a", 2, "read", 1 );
	expectRef( *r, 13, "u", 12, "read" );				// tuple assignment
	expectRef( *r, 13, "swap", 2, "call" );
	expectRef( *r, 13, "v", 12, "read", 1 );
	expectRef( *r, 14, "u", 12, "read" );				// compound literals
	expectRef( *r, 15, "u", 12, "read" );
	expectRef( *r, 15, "use", 5, "call" );
	expectRef( *r, 8, "Boom_vt", 7, "read" );			// throw (Boom){ &Boom_vt, c }
	expectRef( *r, 8, "c", 8, "read", 1 );
	expectRef( *r, 16, "make", 4, "call" );			// with on an rvalue
	expectRef( *r, 16, "u", 12, "read" );
	expectRef( *r, 17, "r", 15, "read" );				// sizeof( r )
	expectRef( *r, 22, "x", 3, "member" );				// a. on the line before

	// A call expression covers its arguments.
	int swap = r->col( 13, "swap" );
	bool call = false;
	for ( const json & e : r->dump["exprs"] ) {
		if ( e["line"] == 13 && e["col"] == swap ) {
			call = true;
			CHECK( e["endCol"] == swap + (int)std::string( "swap( u, v )" ).size() );
		}
	}
	CHECK( call );
	// Desugaring makes blocks at user locations; only the user's are scopes.
	for ( const json & s : r->dump["scopes"] ) {
		CHECK_MESSAGE( ( s["line"] != 13 && s["line"] != 14 && s["line"] != 15 ), s.dump() );
		CHECK_MESSAGE( ! ( s["line"] == 2 && s["col"] == r->col( 2, "swap" ) ), s.dump() );
	}

	// Local typedefs are in their block's scope.
	const json * real = declAt( *r, "Real", 18 );
	const json * small = declAt( *r, "Small", 20 );
	REQUIRE( real );
	REQUIRE( small );
	const json * body = scopeAt( *r, 11, r->col( 11, "{" ) );
	const json * block = scopeAt( *r, 20, 0 );
	REQUIRE( body );
	REQUIRE( block );
	CHECK( scopeHas( *body, *real ) );
	CHECK( scopeHas( *block, *small ) );

	// A generator main's body is its braces, and its parameter is in that scope.
	const json * gmain = nullptr;
	for ( const json * d : declsNamed( *r, "main" ) ) {
		if ( (*d)["file"] == r->file && (*d)["nameRange"]["line"] == 10 ) gmain = d;
	}
	REQUIRE( gmain );
	int brace = r->col( 10, "{" );
	CHECK( (*gmain)["body"]["col"] == brace );
	const json * g = declAt( *r, "g", 10 );
	REQUIRE( g );
	const json * gscope = scopeAt( *r, 10, brace );
	REQUIRE( gscope );
	CHECK( scopeHas( *gscope, *g ) );

	// exception and vtable declarations keep their whole range.
	const json * boom = declAt( *r, "Boom", 6 );
	REQUIRE( boom );
	CHECK( (*boom)["col"] == 0 );
	CHECK( (*boom)["endCol"] == (int)r->line( 6 ).size() );
	CHECK_FALSE( (*boom)["body"].is_null() );
	const json * vt = declAt( *r, "Boom_vt", 7 );
	REQUIRE( vt );
	CHECK( (*vt)["col"] == 0 );
}

TEST_CASE( "translator: generated names are shown as written, operators and postfix calls are refs" ) {
	const Run * r = run( "names.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	for ( const json & d : r->dump["decls"] ) {
		if ( d["file"] != r->file || d["generated"].get<bool>() ) continue;
		for ( const char * k : { "type", "signature", "name" } ) {
			CHECK_MESSAGE( d[k].get<std::string>().find( "__" ) == std::string::npos, d.dump() );
		}
	}
	const json * anon = declAt( *r, "Anon", 1 );
	REQUIRE( anon );
	CHECK( (*anon)["signature"] == "typedef struct { ... } Anon" );
	CHECK_FALSE( (*anon)["typeDecl"].is_null() );			// the anonymous struct, for member completion
	const json * an = declAt( *r, "an", 10 );
	REQUIRE( an );
	CHECK( (*an)["type"] == "Anon" );
	const json * inner = declAt( *r, "Inner", 2 );
	REQUIRE( inner );
	CHECK_FALSE( (*inner)["generated"].get<bool>() );
	const json * in = declAt( *r, "in", 2 );
	REQUIRE( in );
	CHECK( (*in)["type"] == "Inner" );
	const json * anonField = declAt( *r, "anon", 2 );
	REQUIRE( anonField );
	CHECK( (*anonField)["type"] == "(anonymous)" );

	// Generic aggregates: the parameter keeps its name and kind, and its uses are refs.
	const json * box = declAt( *r, "Box", 3 );
	REQUIRE( box );
	CHECK( (*box)["signature"] == "forall( T ) struct Box" );
	const json * val = declAt( *r, "val", 3 );
	REQUIRE( val );
	CHECK( (*val)["type"] == "T" );
	const json * t = declAt( *r, "T", 3 );
	REQUIRE( t );
	CHECK( (*t)["kind"] == "typeParam" );
	CHECK( (*t)["local"] == true );
	expectRef( *r, 3, "T", 3, "type", 1 );
	const json * ref = declAt( *r, "Ref", 4 );
	REQUIRE( ref );
	CHECK( (*ref)["signature"] == "forall( T & ) struct Ref" );

	const json * len = declAt( *r, "?`len", 7 );
	REQUIRE( len );
	CHECK( (*len)["signature"] == "int ?`len( Vec v )" );
	const json * put = declAt( *r, "put", 8 );
	REQUIRE( put );
	CHECK( (*put)["signature"] == "void put( int a, int b = 4, const char *m = \"r\" )" );

	expectRef( *r, 15, "len", 7, "call", 0, 0, "?`len" );	// v`len
	expectRef( *r, 14, "+", 6, "call", 0, 0, "?+?" );		// v + w
}

TEST_CASE( "translator: an error in the range of a for loop is reported once" ) {
	const Run * r = run( "dup_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	REQUIRE( r->dump["diagnostics"].size() == 1 );
	CHECK( r->dump["diagnostics"][0]["line"] == 3 );
}

TEST_CASE( "translator: an error after Resolve leaves the dump complete" ) {
	const Run * r = run( "post_error.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	const json * d = diagnosticOn( *r, 4, "error" );
	REQUIRE( d );
	CHECK( (*d)["message"].get<std::string>().find( "used before being constructed" ) != std::string::npos );
	expectRef( *r, 5, "w", 3, "member" );
}

TEST_CASE( "translator: --lsp-stop-after-resolve drops only the later passes' diagnostics" ) {
	const Run * r = run( "check_error.cfa", false, true );
	if ( ! r ) return;
	checkInvariants( *r );
	CHECK( r->dump["complete"] == true );
	// Check Function Returns runs before Resolve; the self-assignment warning comes from Fix Init, after it.
	CHECK( diagnosticOn( *r, 3, "error" ) );
	CHECK_FALSE( diagnosticOn( *r, 8, "warning" ) );
	const Run * full = run( "check_error.cfa" );
	REQUIRE( full );
	CHECK( r->dump["refs"] == full->dump["refs"] );
	CHECK( r->dump["decls"] == full->dump["decls"] );

	// Fix Init's construction check is skipped too, and no C is generated.
	const Run * post = run( "post_error.cfa", true, true );
	REQUIRE( post );
	CHECK( post->dump["complete"] == true );
	CHECK_FALSE( diagnosticOn( *post, 4, "error" ) );
	CHECK( post->c.empty() );
	expectRef( *post, 5, "w", 3, "member" );

	// A Resolve error still ends the run with an incomplete dump.
	const Run * type = run( "type_error.cfa", false, true );
	REQUIRE( type );
	CHECK( type->dump["complete"] == false );
	CHECK( type->dump["diagnostics"] == run( "type_error.cfa" )->dump["diagnostics"] );
}

TEST_CASE( "translator: --lsp-skip-bodies empties the library's bodies and leaves the dump as it was" ) {
	if ( ! run( "concurrency.cfa" ) ) return;
	const std::vector<std::string> skip = { tools().include, "/usr" };
	for ( const char * name : { "concurrency.cfa", "desugar.cfa", "corun.cfa", "readable.cfa" } ) {
		CAPTURE( name );
		const Run * full = run( name, true );
		const Run * r = run( name, true, false, skip );
		REQUIRE( full );
		REQUIRE( r );
		for ( const auto & [key, value] : full->dump.items() ) {
			CAPTURE( key );
			CHECK( r->dump[key] == value );
		}
		CHECK( r->dump.size() == full->dump.size() );
	}
	// The coroutine, monitor and thread headers define functions; their bodies are gone from the C.
	CHECK( run( "concurrency.cfa", true, false, skip )->c.size() < run( "concurrency.cfa", true )->c.size() );

	// A focus file keeps its bodies under a skipped directory: Fix Init's self-assignment warning is still there.
	const Run * full = run( "check_error.cfa" );
	const Run * own = run( "check_error.cfa", false, false, { fs::path( full->file ).parent_path().string() } );
	REQUIRE( own );
	CHECK( diagnosticOn( *own, 8, "warning" ) );
	CHECK( own->dump == full->dump );
}

TEST_CASE( "translator: bytes that are not UTF-8 in messages don't break the dump" ) {
	const Run * nbsp = run( "nbsp.cfa" );					// run() requires exit status 0 and parses the JSON
	if ( ! nbsp ) return;
	const json * d = diagnosticOn( *nbsp, 3, "error" );
	REQUIRE( d );
	CHECK( (*d)["message"].get<std::string>().find( "\\xc2" ) != std::string::npos );
	const Run * latin1 = run( "latin1.cfa" );
	REQUIRE( latin1 );
	CHECK( diagnosticOn( *latin1, 4, "error" ) );
}

TEST_CASE( "translator: a failed assertion still writes the dump" ) {
	if ( ! run( "overload.cfa" ) ) return;				// skips without the translator
	std::string path = fs::absolute( fs::path( tools().fixtures ) / "translator" / "overload.cfa" ).lexically_normal().string();
	Translation t = translateText( path, readFile( path ), "CFA_LSP_TEST_CRASH=assert" );
	INFO( t.err );
	REQUIRE( t.preprocessed );
	CHECK( t.signal == 0 );
	REQUIRE( t.status == 0 );
	json dump = json::parse( t.dump );
	auto internal = diagnosticsStarting( dump, "internal translator error: assertion" );
	REQUIRE( internal.size() == 1 );
	CHECK( internal[0]["message"].get<std::string>().find( "CFA_LSP_TEST_CRASH" ) != std::string::npos );
	CHECK( internal[0]["severity"] == "error" );
	CHECK( internal[0]["file"] == path );
	CHECK( internal[0]["line"] == 1 );
	CHECK( internal[0]["col"] == 0 );
	// The assertion fails after the snapshot of a resolved unit, so that is kept.
	CHECK( dump["complete"] == true );
	CHECK_FALSE( dump["decls"].empty() );
	CHECK_FALSE( dump["refs"].empty() );
}

TEST_CASE( "translator: a fatal signal still writes the dump" ) {
	if ( ! run( "overload.cfa" ) ) return;
	std::string path = fs::absolute( fs::path( tools().fixtures ) / "translator" / "overload.cfa" ).lexically_normal().string();
	Translation t = translateText( path, readFile( path ), "CFA_LSP_TEST_CRASH=segv" );
	INFO( t.err );
	REQUIRE( t.preprocessed );
	CHECK( t.signal == 0 );
	REQUIRE( t.status == 0 );
	json dump = json::parse( t.dump );
	auto internal = diagnosticsStarting( dump, "internal translator error: segmentation fault" );
	REQUIRE( internal.size() == 1 );
	CHECK( internal[0]["line"] == 1 );
	// The crash comes before any pass, so there is nothing but the diagnostic.
	CHECK( dump["complete"] == false );
	CHECK( dump["decls"].empty() );
}

// The first identifier on a line that is not a keyword, as [start, end), or start == npos.
static std::pair<size_t, size_t> firstName( const std::string & line ) {
	static const std::set<std::string> keywords = { "auto", "bool", "break", "case", "catch", "char", "const",
		"continue", "coroutine", "default", "define", "do", "double", "else", "enum", "exception", "extern", "float",
		"for", "forall", "if", "include", "inline", "int", "long", "monitor", "mutex", "resume", "return", "short",
		"signed", "sizeof", "static", "struct", "suspend", "switch", "thread", "throw", "trait", "try", "typedef",
		"typeof", "union", "unsigned", "vtable", "void", "while", "with" };
	auto idStart = []( char c ) { return isalpha( (unsigned char)c ) || c == '_'; };
	auto idChar = []( char c ) { return isalnum( (unsigned char)c ) || c == '_'; };
	size_t lineComment = line.find( "//" );
	for ( size_t i = 0; i < line.size() && i < lineComment; ) {
		if ( line[i] == '"' || line[i] == '\'' ) return { std::string::npos, 0 };	// leave literals alone
		if ( ! idStart( line[i] ) || ( i > 0 && idChar( line[i - 1] ) ) ) {
			i += 1;
			continue;
		}
		size_t end = i;
		while ( end < line.size() && idChar( line[end] ) ) end += 1;
		if ( ! keywords.count( line.substr( i, end - i ) ) ) return { i, end };
		i = end;
	}
	return { std::string::npos, 0 };
}

// A half-typed file reaches the passes before Resolve with ASTs the normal compiler never sees, because it stops at
// the first error. Each fixture cut after each of its lines, and a sample of mutations (a line left out, doubled,
// swapped with the next, or with its first name replaced by an undeclared one), must give a well-formed dump with no
// internal errors. The project and demo fixtures include fstream.hfa, which makes each run several times slower, so
// they are cut after every third line only. CFA_LSP_FUZZ=all cuts after every line and applies every mutation to
// every line, which takes about five times as long.
TEST_CASE( "translator: truncated and mutated fixtures always give a dump" ) {
	if ( ! run( "overload.cfa" ) ) return;
	struct Job {
		std::string path, text, what;
		Translation result;
	};
	const bool all = env( "CFA_LSP_FUZZ" ) == "all";
	const int sample = 6;								// otherwise one mutation every this many lines
	int counter = 0;
	std::vector<Job> jobs;
	for ( const std::string dir : { "translator", "project", "demo" } ) {
		const int stride = all || dir == "translator" ? 1 : 3;
		std::vector<std::string> files;
		for ( const auto & e : fs::directory_iterator( fs::path( tools().fixtures ) / dir ) ) {
			if ( e.path().extension() == ".cfa" ) files.push_back( fs::absolute( e.path() ).lexically_normal().string() );
		}
		std::sort( files.begin(), files.end() );
		for ( const std::string & path : files ) {
			std::stringstream in( readFile( path ) );
			std::vector<std::string> lines;
			for ( std::string l; std::getline( in, l ); ) lines.push_back( l );
			std::string name = fs::path( path ).filename().string();
			// The file with lines [from, to) replaced by `with`.
			auto edit = [&]( int from, int to, const std::string & with ) {
				std::string text;
				for ( int i = 0; i < from; i += 1 ) text += lines[i] + "\n";
				text += with;
				for ( int i = to; i < (int)lines.size(); i += 1 ) text += lines[i] + "\n";
				return text;
			};
			for ( int k = 0; k < (int)lines.size(); k += 1 ) {
				std::string at = std::to_string( k + 1 );
				// The whole file is covered by the other tests.
				if ( k % stride == 0 ) {
					jobs.push_back( { path, edit( k, (int)lines.size(), "" ), name + " cut after line " + std::to_string( k ), {} } );
				}
				for ( int kind = 0; kind < 4; kind += 1 ) {
					if ( ! all && ( counter % sample != 0 || counter / sample % 4 != kind ) ) continue;
					auto [from, to] = firstName( lines[k] );
					if ( kind == 0 ) {
						jobs.push_back( { path, edit( k, k + 1, "" ), name + " without line " + at, {} } );
					} else if ( kind == 1 ) {
						jobs.push_back( { path, edit( k, k + 1, lines[k] + "\n" + lines[k] + "\n" ), name + " line " + at + " twice", {} } );
					} else if ( kind == 2 && k + 1 < (int)lines.size() ) {
						jobs.push_back( { path, edit( k, k + 2, lines[k + 1] + "\n" + lines[k] + "\n" ),
							name + " lines " + at + " and " + std::to_string( k + 2 ) + " swapped", {} } );
					} else if ( kind == 3 && from != std::string::npos ) {
						std::string renamed = lines[k].substr( 0, from ) + "zz_undeclared" + lines[k].substr( to );
						jobs.push_back( { path, edit( k, k + 1, renamed + "\n" ), name + " line " + at + " as: " + renamed, {} } );
					}
				}
				counter += 1;
			}
		}
	}

	auto start = std::chrono::steady_clock::now();
	std::atomic<size_t> next{ 0 };
	std::vector<std::thread> workers;
	unsigned threads = std::max( 2u, std::thread::hardware_concurrency() );
	for ( unsigned i = 0; i < threads; i += 1 ) {
		workers.emplace_back( [&] {
			for ( size_t j = next++; j < jobs.size(); j = next++ ) jobs[j].result = translateText( jobs[j].path, jobs[j].text );
		} );
	}
	for ( std::thread & w : workers ) w.join();
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start ).count();

	int skipped = 0, failed = 0;
	for ( const Job & job : jobs ) {
		const Translation & t = job.result;
		if ( ! t.preprocessed ) {
			skipped += 1;
			continue;
		}
		std::string problem;
		if ( t.signal ) problem = "killed by signal " + std::to_string( t.signal );
		else if ( t.status != 0 ) problem = "exit status " + std::to_string( t.status );
		else problem = dumpProblem( t.dump );
		if ( problem.empty() ) continue;
		failed += 1;
		if ( failed <= 80 ) {
			FAIL_CHECK( job.what << ": " << problem << "\n" << head( t.err ) );
		}
	}
	MESSAGE( jobs.size() << " variants (" << skipped << " not preprocessed, " << failed << " failed) on "
		<< threads << " threads in " << ms << " ms" );
	CHECK( failed == 0 );
}

TEST_CASE( "translator: array parameters and dimensions" ) {
	const Run * r = run( "coverage.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	INFO( "diagnostics: " << r->dump["diagnostics"].dump() );
	CHECK( r->dump["complete"] == true );
	// Array parameters show as written, not decayed to pointers.
	const json * sum = declAt( *r, "sum", 11 );
	REQUIRE( sum );
	CHECK( (*sum)["signature"] == "int sum( int n, int a[], int b[N] )" );
	const json * a = declAt( *r, "a", 11 );
	REQUIRE( a );
	CHECK( (*a)["kind"] == "parameter" );
	CHECK( (*a)["type"] == "int []" );
	CHECK( (*a)["signature"] == "int a[]" );
	// Names in array dimensions are refs: globals, fields, locals and parameters.
	expectRef( *r, 4, "N", 2, "read" );
	expectRef( *r, 5, "M", 3, "read" );
	expectRef( *r, 16, "M", 3, "read" );
	expectRef( *r, 11, "N", 2, "read" );
}

TEST_CASE( "translator: labels" ) {
	const Run * r = run( "coverage.cfa" );
	if ( ! r ) return;
	const json * done = declAt( *r, "done", 28 );
	REQUIRE( done );
	CHECK( (*done)["kind"] == "label" );
	CHECK( (*done)["local"] == true );
	CHECK( (*done)["nameRange"]["col"] == 0 );
	CHECK( (*done)["nameRange"]["endCol"] == 4 );
	const json * mainFn = declAt( *r, "main", 15 );
	REQUIRE( mainFn );
	CHECK( (*done)["parent"] == (*mainFn)["id"] );
	REQUIRE( declAt( *r, "outer", 25 ) );
	expectRef( *r, 23, "done", 28, "read" );			// goto before the label
	expectRef( *r, 26, "outer", 25, "read" );			// break outer
}

TEST_CASE( "translator: type parameters in assertions and trait arguments" ) {
	const Run * r = run( "coverage.cfa" );
	if ( ! r ) return;
	expectRef( *r, 12, "T", 12, "type", 1 );			// { int ?<?( T, T ); }
	expectRef( *r, 12, "T", 12, "type", 2 );
	expectRef( *r, 14, "S", 14, "type", 1 );			// Shape( S )
	expectRef( *r, 14, "Shape", 13, "type" );
	// The assertions copied from the trait are located in the trait, and are not refs to twice's S.
	const json * s = declAt( *r, "S", 14 );
	REQUIRE( s );
	for ( const json & ref : r->dump["refs"] ) {
		if ( ref["decl"] == (*s)["id"] ) CHECK_MESSAGE( ref["line"] == 14, ref.dump() );
	}
}

TEST_CASE( "translator: subscript, call and constructor operators, and operators split across lines" ) {
	const Run * r = run( "coverage.cfa" );
	if ( ! r ) return;
	expectRef( *r, 21, "[", 6, "call", 0, 0, "?[?]" );		// v[2]
	expectRef( *r, 21, "(", 8, "call", 0, 0, "?()" );		// f( 3 )
	expectRef( *r, 19, "{", 10, "call", 0, 0, "?{}" );		// Pt q = { 1, 2, 3 }
	expectRef( *r, 20, "{", 10, "call", 0, 0, "?{}" );		// q{ 4, 5, 6 }
	// The declarations of arrays are not subscripts.
	CHECK_FALSE( refAt( *r, 16, r->col( 16, "[" ) ) );
	CHECK_FALSE( refAt( *r, 4, r->col( 4, "[" ) ) );
	// i = i
	// + 1;
	INFO( "refs on line 29:" << refsOn( *r, 29 ) );
	const json * plus = refAt( *r, 29, 0 );
	REQUIRE( plus );
	CHECK( (*plus)["endCol"] == 1 );
	const json * decl = declById( *r, (*plus)["decl"] );
	REQUIRE( decl );
	CHECK( (*decl)["name"] == "?+?" );
}

TEST_CASE( "translator: with and member access are told apart by the AST" ) {
	const Run * r = run( "coverage.cfa" );
	if ( ! r ) return;
	expectRef( *r, 30, "x", 9, "with" );
	// q. and y are more than 8 lines apart, so cpp drops the blank lines in between.
	expectRef( *r, 42, "y", 9, "member" );
}

TEST_CASE( "translator: code that desugaring moves into a generated function has refs" ) {
	const Run * r = run( "corun.cfa" );
	if ( ! r ) return;
	checkInvariants( *r );
	INFO( "diagnostics: " << r->dump["diagnostics"].dump() );
	CHECK( r->dump["complete"] == true );
	expectRef( *r, 6, "bump", 3, "call" );
	expectRef( *r, 6, "total", 5, "read" );
	expectRef( *r, 6, "step", 6, "read", 1 );
	expectRef( *r, 7, "bump", 3, "call" );
	expectRef( *r, 7, "total", 5, "read" );
	const json * step = declAt( *r, "step", 6 );
	REQUIRE( step );
	CHECK( (*step)["kind"] == "variable" );
	CHECK( (*step)["local"] == true );
	// The braces of corun are a scope holding its declarations.
	const json * block = scopeAt( *r, 6, r->col( 6, "{" ) );
	REQUIRE( block );
	CHECK( scopeHas( *block, *step ) );
	// The generated function is not dumped, and makes no scope at corun.
	for ( const json & s : r->dump["scopes"] ) {
		CHECK_MESSAGE( ! ( s["line"] == 7 ), s.dump() );
		CHECK_MESSAGE( ! ( s["line"] == 6 && s["col"] == 0 ), s.dump() );
		CHECK_MESSAGE( ! ( s["line"] == 8 && s["col"] == 0 ), s.dump() );
	}
	// cofor ( i; 3 ) { ... }
	expectRef( *r, 8, "bump", 3, "call" );
	expectRef( *r, 8, "total", 5, "read" );
	// A known gap (see docs/limits.md): in the body, i names the copy that cofor makes in its generated function,
	// which is a generated declaration.
	INFO( "refs on line 8:" << refsOn( *r, 8 ) );
	CHECK_FALSE( refAt( *r, 8, r->col( 8, "i", 1 ) ) );
}

namespace {

// The cforall/tests programs that --lsp-prune-headers is checked on, besides the fixtures: a sample of each kind of
// program, chosen so the whole check takes a minute or two.
const char * const prunePrograms[] = {
	// Basics, overloading and polymorphism.
	"abs.cfa", "alloc.cfa", "array.cfa", "cast.cfa", "castError.cfa", "complex.cfa", "designations.cfa", "enum.cfa",
	"forall.cfa", "function-operator.cfa", "functions.cfa", "genericUnion.cfa", "identity.cfa", "maybe.cfa",
	"minmax.cfa", "nested-types.cfa", "operators.cfa", "opt-params.cfa", "poly-member.cfa", "polymorphism.cfa",
	"poly-selection.cfa", "rational.cfa", "references.cfa", "searchsort.cfa", "simpleGenericTriple.cfa", "sum.cfa",
	"swap.cfa", "switch.cfa", "time.cfa", "typeof.cfa", "userLiterals.cfa", "var-assert.cfa", "vector.cfa",
	"voidPtr.cfa", "withconflict.cfa", "zero_one.cfa", "math.cfa", "random.cfa", "strstream.cfa",
	// Concurrency: threads, monitors, waitfor, waituntil, actors, channels, futures, mutex statements, locks.
	"concurrency/monitor.cfa", "concurrency/thread.cfa", "concurrency/join.cfa", "concurrency/multi-monitor.cfa",
	"concurrency/cofor.cfa", "concurrency/ctor-check.cfa", "concurrency/keywordErrors.cfa",
	"concurrency/mainError.cfa", "concurrency/waitfor/when.cfa", "concurrency/waitfor/else.cfa",
	"concurrency/waitfor/dtor.cfa", "concurrency/waituntil/channels.cfa", "concurrency/waituntil/futures.cfa",
	"concurrency/waituntil/locks.cfa", "concurrency/actors/pingpong.cfa", "concurrency/actors/types.cfa",
	"concurrency/channels/ping_pong.cfa", "concurrency/futures/basic.cfa", "concurrency/mutexstmt/locks.cfa",
	"concurrency/examples/boundedBufferINT.cfa", "concurrency/examples/datingService.cfa",
	"concurrency/unified_locking/locks.cfa",
	// Coroutines and generators.
	"coroutine/fibonacci.cfa", "coroutine/prodcons.cfa", "coroutine/fmtLines.cfa", "coroutine/raii.cfa",
	"generator/fibonacci.cfa", "generator/fmtLines.cfa",
	// Exceptions.
	"exceptions/terminate.cfa", "exceptions/resume.cfa", "exceptions/finally.cfa", "exceptions/conditional.cfa",
	"exceptions/data-except.cfa", "exceptions/defaults.cfa", "exceptions/polymorphic.cfa",
	"exceptions/virtual-cast.cfa", "exceptions/virtual-poly.cfa", "exceptions/type-check.cfa",
	// I/O, strings and collections.
	"io/io.cfa", "io/manipulatorsOutput1.cfa", "io/manipulatorsInput.cfa", "collections/string-api-coverage.cfa",
	"collections/string-operator.cfa", "collections/vector-demo.cfa", "collections/queue.cfa",
	"collections/sequence.cfa", "list/dlist-insert-remove.cfa",
	// Enumerations, construction, tuples, control flow and checks that report errors.
	"enum_tests/planet.cfa", "enum_tests/position.cfa", "enum_tests/stringEnum.cfa", "enum_tests/structEnum.cfa",
	"enum_tests/inc-dec.cfa", "raii/ctor-autogen.cfa", "raii/dtor-early-exit.cfa", "raii/memberCtors.cfa",
	"raii/partial.cfa", "tuple/tupleAssign.cfa", "tuple/tupleFunction.cfa", "tuple/tuplePolymorphism.cfa",
	"tuple/tupleVariadic.cfa", "ctrl-flow/loopctrl.cfa", "ctrl-flow/labelledExit.cfa", "errors/completeType.cfa",
	"errors/scope.cfa", "warnings/self-assignment.cfa", "algorithms/range_test.cfa",
};

struct PruneRun {
	std::string problem;								// why the run gave no dump, or ""
	json dump;
	int gccStatus = -1;									// -1: no C was generated
	std::vector<std::string> gccMain;					// gcc's messages about lines of the program
};

// Two things in the resolver's long messages change with pruning. The type variables are numbered across the whole
// unit (_12_3_T), so the numbers get smaller. And the resolver lists alternatives of the same cost in the order of a
// hash table, which depends on how many declarations it holds. So the detail is compared as a sorted list of lines
// with the numbers taken out. Nothing else in a dump depends on either.
void normalizeDetails( json & dump ) {
	static const std::regex numbered( "_[0-9]+_[0-9]+_" );
	if ( ! dump.contains( "diagnostics" ) ) return;
	for ( json & d : dump["diagnostics"] ) {
		if ( ! d.contains( "detail" ) ) continue;
		std::stringstream in( std::regex_replace( d["detail"].get<std::string>(), numbered, "_N_N_" ) );
		std::vector<std::string> lines;
		for ( std::string l; std::getline( in, l ); ) lines.push_back( l );
		std::sort( lines.begin(), lines.end() );
		std::string sorted;
		for ( const std::string & l : lines ) sorted += l + "\n";
		d["detail"] = sorted;
	}
}

// The server's three ways of running the translator: a check of an open file (library and system bodies skipped, C
// generated), the same with skipSystemBodies off, and the index (stops after Resolve, every project header a focus
// file, no C).
enum class PruneMode { Check, NoSkip, Index };

// Translates `path` as the server does in `how` (Checker::translatorCommand), with or without --lsp-prune-headers,
// and runs the server's gcc check on the C.
PruneRun pruneRun( const std::string & path, const std::vector<std::string> & headers, PruneMode how,
				   const fs::path & work, bool prune ) {
	const Tools & t = tools();
	PruneRun out;
	std::string mode = prune ? "pruned" : "full";
	fs::path out_json = work / ( mode + ".json" ), c = work / ( mode + ".c" ), err = work / ( mode + ".err" );
	std::string prefix = fs::path( t.include ).parent_path().string();
	std::string cmd = quote( t.translator ) + " --lsp " + quote( out_json.string() ) + " --lsp-focus " + quote( path );
	if ( how == PruneMode::Index ) {
		cmd += " --lsp-stop-after-resolve";
		for ( const std::string & h : headers ) cmd += " --lsp-focus " + quote( h );
	} else {
		cmd += " --lsp-c-out " + quote( c.string() );
	}
	cmd += " -Wall --prelude-dir=" + quote( t.prelude ) + " -L --colors=never";
	if ( how != PruneMode::NoSkip ) {
		for ( const std::string & dir : { t.include, prefix + "/lib", std::string( "/usr" ), std::string( "/lib" ),
				std::string( "/lib64" ), std::string( "/opt" ) } ) {
			cmd += " --lsp-skip-bodies " + quote( dir );
		}
	}
	if ( prune ) cmd += " --lsp-prune-headers";
	cmd += " " + quote( ( work / "in.i" ).string() ) + " > " + quote( err.string() ) + " 2>&1";
	int rc = std::system( cmd.c_str() );
	if ( ! WIFEXITED( rc ) || WEXITSTATUS( rc ) != 0 ) {
		out.problem = mode + " translation failed: " + head( readFile( err ) );
		return out;
	}
	out.dump = json::parse( readFile( out_json ), nullptr, false );
	if ( out.dump.is_discarded() ) {
		out.problem = mode + " dump is not JSON";
		return out;
	}
	normalizeDetails( out.dump );
	if ( how != PruneMode::Index && fs::exists( c ) && fs::file_size( c ) > 0 ) {
		// Checker::backendCommand with the server's default flags.
		std::string gcc = "gcc -fsyntax-only -fdiagnostics-plain-output -fdiagnostics-column-unit=byte -x cpp-output"
			" -mcx16 -m64 -fexceptions -fwrapv -Wall -Wextra -Wno-deprecated -Wno-strict-aliasing"
			" -Wno-cast-function-type -std=gnu11 " + quote( c.string() ) + " > " + quote( err.string() ) + " 2>&1";
		int g = std::system( gcc.c_str() );
		out.gccStatus = WIFEXITED( g ) ? WEXITSTATUS( g ) : -2;
		std::stringstream lines( readFile( err ) );
		for ( std::string l; std::getline( lines, l ); ) {
			if ( l.rfind( path + ":", 0 ) == 0 ) out.gccMain.push_back( l );
		}
	}
	return out;
}

// Where two dumps first differ, or "".
std::string firstDifference( const json & a, const json & b, const std::string & at = "" ) {
	if ( a.type() != b.type() ) return at + ": " + a.dump().substr( 0, 300 ) + " vs " + b.dump().substr( 0, 300 );
	if ( a.is_object() ) {
		for ( const auto & [key, value] : a.items() ) {
			if ( ! b.contains( key ) ) return at + "/" + key + " only without pruning";
			std::string d = firstDifference( value, b[key], at + "/" + key );
			if ( ! d.empty() ) return d;
		}
		for ( const auto & [key, value] : b.items() ) {
			if ( ! a.contains( key ) ) return at + "/" + key + " only with pruning";
		}
		return "";
	}
	if ( a.is_array() ) {
		for ( size_t i = 0; i < a.size() && i < b.size(); i += 1 ) {
			std::string d = firstDifference( a[i], b[i], at + "[" + std::to_string( i ) + "]" );
			if ( ! d.empty() ) return d;
		}
		if ( a.size() != b.size() ) {
			return at + ": " + std::to_string( a.size() ) + " elements without pruning, " + std::to_string( b.size() ) + " with";
		}
		return "";
	}
	return a == b ? "" : at + ": " + a.dump().substr( 0, 300 ) + " vs " + b.dump().substr( 0, 300 );
}

} // namespace

// --lsp-prune-headers must change nothing the server reads: the whole dump (diagnostics, the declarations of every
// file in the same order and with the same ids, refs, exprs and scopes) is the same with and without it, and so are
// gcc's verdict on the generated C and its messages about the program's lines. tests/fixtures/prune holds programs
// that went wrong once.
TEST_CASE( "translator: --lsp-prune-headers leaves the dump and the C as they were" ) {
	if ( ! run( "overload.cfa" ) ) return;
	const Tools & t = tools();
	std::vector<std::string> files;
	for ( const char * dir : { "translator", "demo", "project", "prune" } ) {
		for ( const auto & e : fs::directory_iterator( fs::path( t.fixtures ) / dir ) ) {
			if ( e.path().extension() == ".cfa" ) files.push_back( fs::absolute( e.path() ).lexically_normal().string() );
		}
	}
	std::sort( files.begin(), files.end() );
	fs::path fixtures = fs::absolute( fs::path( t.fixtures ) ).lexically_normal();
	fs::path tests = ( fixtures / ".." / ".." / "cforall" / "tests" ).lexically_normal();
	for ( const char * name : prunePrograms ) files.push_back( ( tests / name ).string() );
	// Headers checked as the main file: project ones, and a libcfa one, which is a focus file under a skipped
	// directory.
	files.push_back( ( fixtures / "project" / "geometry.hfa" ).string() );
	files.push_back( ( fixtures / "prune" / "user-header.hfa" ).string() );
	files.push_back( ( fs::path( t.include ) / "cfa" / "fstream.hfa" ).string() );

	struct Job {
		std::string path;
		PruneMode how;
		std::vector<std::string> headers;				// the index's other focus files
		std::string skipped, problem;
	};
	std::vector<Job> jobs;
	for ( const std::string & f : files ) jobs.push_back( { f, PruneMode::Check, {}, "", "" } );
	// The index and skipSystemBodies=false on part of the sample. The index makes each header next to a fixture a
	// focus file, as it does with a project's headers.
	auto siblings = []( const std::string & f ) {
		std::vector<std::string> out;
		for ( const auto & e : fs::directory_iterator( fs::path( f ).parent_path() ) ) {
			if ( e.path().extension() == ".hfa" ) out.push_back( e.path().string() );
		}
		std::sort( out.begin(), out.end() );
		return out;
	};
	for ( const char * f : { "demo/counter.cfa", "project/geometry.cfa", "project/broken.cfa", "prune/user-header.cfa",
			"prune/any-type-input.cfa", "prune/library-errors.cfa" } ) {
		std::string path = ( fixtures / f ).string();
		jobs.push_back( { path, PruneMode::Index, siblings( path ), "", "" } );
	}
	for ( const char * name : { "coroutine/prodcons.cfa", "concurrency/monitor.cfa", "exceptions/terminate.cfa",
			"io/io.cfa", "enum_tests/planet.cfa" } ) {
		jobs.push_back( { ( tests / name ).string(), PruneMode::Index, {}, "", "" } );
	}
	for ( const char * f : { "demo/counter.cfa", "project/geometry.cfa", "prune/user-header.cfa",
			"prune/library-errors.cfa", "prune/any-type-input.cfa" } ) {
		jobs.push_back( { ( fixtures / f ).string(), PruneMode::NoSkip, {}, "", "" } );
	}
	for ( const char * name : { "coroutine/prodcons.cfa", "exceptions/terminate.cfa" } ) {
		jobs.push_back( { ( tests / name ).string(), PruneMode::NoSkip, {}, "", "" } );
	}
	auto start = std::chrono::steady_clock::now();
	std::atomic<size_t> next{ 0 };
	std::vector<std::thread> workers;
	unsigned threads = std::max( 2u, std::thread::hardware_concurrency() );
	for ( unsigned i = 0; i < threads; i += 1 ) {
		workers.emplace_back( [&] {
			for ( size_t j = next++; j < jobs.size(); j = next++ ) {
				Job & job = jobs[j];
				if ( ! fs::exists( job.path ) ) {
					job.problem = "missing";
					continue;
				}
				std::string dirTemplate = ( fs::temp_directory_path() / "cfa-lsp-prune-XXXXXX" ).string();
				std::vector<char> buf( dirTemplate.begin(), dirTemplate.end() );
				buf.push_back( '\0' );
				if ( ! mkdtemp( buf.data() ) ) {
					job.problem = "mkdtemp failed";
					continue;
				}
				fs::path work( buf.data() );
				std::string pre = quote( t.cfa ) + " -E " + quote( job.path ) + " > " + quote( ( work / "in.i" ).string() )
					+ " 2> /dev/null";
				if ( std::system( pre.c_str() ) != 0 ) {
					job.skipped = "cfa -E failed";
				} else {
					PruneRun full = pruneRun( job.path, job.headers, job.how, work, false );
					if ( ! full.problem.empty() ) {
						job.skipped = full.problem;
					} else {
						PruneRun pruned = pruneRun( job.path, job.headers, job.how, work, true );
						std::string d;
						if ( ! pruned.problem.empty() ) {
							job.problem = pruned.problem;
						} else if ( d = firstDifference( full.dump, pruned.dump ); ! d.empty() ) {
							job.problem = "dumps differ at " + d;
						} else if ( full.gccStatus != pruned.gccStatus ) {
							job.problem = "gcc exit status " + std::to_string( full.gccStatus ) + " without pruning, "
								+ std::to_string( pruned.gccStatus ) + " with";
							for ( size_t k = 0; k < pruned.gccMain.size() && k < 3; k += 1 ) job.problem += "\n" + pruned.gccMain[k];
						} else if ( full.gccMain != pruned.gccMain ) {
							job.problem = "gcc's messages about the program differ";
							for ( const std::string & l : full.gccMain ) job.problem += "\n  without: " + l;
							for ( const std::string & l : pruned.gccMain ) job.problem += "\n  with:    " + l;
						}
					}
				}
				std::error_code ec;
				fs::remove_all( work, ec );
			}
		} );
	}
	for ( std::thread & w : workers ) w.join();
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start ).count();

	int compared = 0;
	for ( const Job & job : jobs ) {
		const char * how = job.how == PruneMode::Index ? " (index)" : job.how == PruneMode::NoSkip ? " (no skip)" : "";
		if ( ! job.skipped.empty() ) {
			MESSAGE( "not compared: " << job.path << how << ": " << job.skipped );
			continue;
		}
		CHECK_MESSAGE( job.problem.empty(), job.path << how << ": " << job.problem );
		if ( job.problem.empty() ) compared += 1;
	}
	MESSAGE( compared << " of " << jobs.size() << " runs identical with --lsp-prune-headers, on " << threads
		<< " threads in " << ms << " ms" );
	// The sample must not quietly shrink: most of it translates.
	CHECK( compared >= 80 );
}
