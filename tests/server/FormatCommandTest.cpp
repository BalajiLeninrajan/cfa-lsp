#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

#include "server/FormatCommand.hpp"

using namespace cfalsp;
namespace fs = std::filesystem;

namespace {

const char * const messy = "int f(){\nreturn 1;   \n}";
const char * const tidy = "int f() {\n\treturn 1;\n}\n";

struct TempDir {
	fs::path path;
	TempDir() {
		path = fs::temp_directory_path() / ( "cfa-lsp-format-" + std::to_string( getpid() ) );
		fs::remove_all( path );
		fs::create_directories( path );
	}
	~TempDir() { fs::remove_all( path ); }
};

void put( const fs::path & p, const std::string & s ) {
	fs::create_directories( p.parent_path() );
	std::ofstream( p, std::ios::binary ) << s;
}

std::string get( const fs::path & p ) {
	std::ifstream f( p, std::ios::binary );
	std::ostringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

struct Run {
	int status;
	std::string out, err;
};

Run run( std::vector<std::string> args, const std::string & input = "" ) {
	std::istringstream in( input );
	std::ostringstream out, err;
	int status = formatCommand( args, in, out, err );
	return { status, out.str(), err.str() };
}

} // namespace

TEST_CASE( "format command: a directory is formatted recursively, .cfa and .hfa only" ) {
	TempDir t;
	put( t.path / "a.cfa", messy );
	put( t.path / "sub/b.hfa", messy );
	put( t.path / "c.txt", messy );
	put( t.path / ".git/d.cfa", messy );
	Run r = run( { t.path.string() } );
	CHECK( r.status == 0 );
	CHECK( r.err == "" );
	CHECK( get( t.path / "a.cfa" ) == tidy );
	CHECK( get( t.path / "sub/b.hfa" ) == tidy );
	CHECK( get( t.path / "c.txt" ) == messy );
	CHECK( get( t.path / ".git/d.cfa" ) == messy );
}

TEST_CASE( "format command: --check lists files and writes nothing" ) {
	TempDir t;
	put( t.path / "a.cfa", messy );
	put( t.path / "b.cfa", tidy );
	Run r = run( { "--check", t.path.string() } );
	CHECK( r.status == 1 );
	CHECK( r.out == ( t.path / "a.cfa" ).string() + "\n" );
	CHECK( get( t.path / "a.cfa" ) == messy );
	CHECK( run( { "--check", ( t.path / "b.cfa" ).string() } ).status == 0 );
}

TEST_CASE( "format command: a file named directly is formatted whatever its extension" ) {
	TempDir t;
	put( t.path / "c.txt", messy );
	CHECK( run( { ( t.path / "c.txt" ).string() } ).status == 0 );
	CHECK( get( t.path / "c.txt" ) == tidy );
}

TEST_CASE( "format command: - reads stdin and writes stdout" ) {
	Run r = run( { "--spaces", "2", "-" }, messy );
	CHECK( r.status == 0 );
	CHECK( r.out == "int f() {\n  return 1;\n}\n" );
}

TEST_CASE( "format command: bad arguments" ) {
	Run none = run( {} );
	CHECK( none.status == 2 );
	CHECK( none.err.find( "cfa-lsp format ." ) != std::string::npos );
	CHECK( run( { "--spaces" } ).status == 2 );
	CHECK( run( { "--spaces", "0", "x" } ).status == 2 );
	CHECK( run( { "--bogus", "x" } ).status == 2 );
	CHECK( run( { "/no/such/path.cfa" } ).status == 2 );
	Run help = run( { "--help" } );
	CHECK( help.status == 0 );
	CHECK( help.out.find( "--check" ) != std::string::npos );
}
