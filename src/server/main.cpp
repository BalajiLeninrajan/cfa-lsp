// cfa-lsp: a language server for Cforall. Speaks LSP on stdin/stdout; logs
// to stderr when CFA_LSP_LOG is set. `cfa-lsp format` formats files instead.
#include <pthread.h>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "Checker.hpp"
#include "FormatCommand.hpp"
#include "Log.hpp"
#include "Server.hpp"
#include "Toolchain.hpp"
#include "Version.hpp"

namespace {

const char * const usage =
	"usage: cfa-lsp [--stdio]           run the language server\n"
	"       cfa-lsp format [options] PATH...\n"
	"       cfa-lsp --version\n"
	"\n"
	"With no command, cfa-lsp is a Cforall language server that speaks LSP on\n"
	"stdin and stdout. Editors start it themselves; the README has the setup.\n"
	"\n"
	"Commands:\n"
	"  format PATH...    Format .cfa and .hfa files in place. A directory is\n"
	"                    searched recursively. Only whitespace changes.\n"
	"                    'cfa-lsp format --help' lists the options.\n"
	"\n"
	"Examples:\n"
	"  cfa-lsp format .              format every .cfa and .hfa under here\n"
	"  cfa-lsp format --check .      list the files that need formatting\n"
	"\n"
	"Environment:\n"
	"  CFA_LSP_LOG=error|warn|info|debug   log to stderr\n"
	"  CFA_LSP_TRANSLATOR=PATH             the forked cfa-cpp, if it isn't next\n"
	"                                      to cfa-lsp\n"
	"\n"
	"Compiler flags come from a cfa_flags.txt in the file's directory or a\n"
	"parent. Server options are in docs/configuration.md.\n";

} // namespace

int main( int argc, char * argv[] ) {
	if ( argc > 1 && std::string( argv[1] ) == "format" ) {
		std::vector<std::string> args( argv + 2, argv + argc );
		return cfalsp::formatCommand( args, std::cin, std::cout, std::cerr );
	}
	for ( int i = 1; i < argc; i += 1 ) {
		std::string a = argv[i];
		if ( a == "--version" ) {
			std::printf( "cfa-lsp %s\n", cfalsp::version );
			return 0;
		}
		if ( a == "--help" || a == "-h" ) {
			std::fputs( usage, stdout );
			return 0;
		}
		// --stdio and anything else editors pass is accepted and ignored.
	}
	std::signal( SIGPIPE, SIG_IGN );
	cfalsp::log::init();

	// Termination signals are taken by one thread, which stops the check in
	// flight before the process ends. Otherwise its processes, which run in
	// their own process group, would outlive the server, and so would its
	// temp directory with a copy of the buffer. Blocked here, before any
	// other thread starts, so every thread inherits the mask; children get an
	// empty one (see runProcess).
	sigset_t stop;
	sigemptyset( &stop );
	for ( int sig : { SIGTERM, SIGHUP, SIGINT } ) sigaddset( &stop, sig );
	pthread_sigmask( SIG_BLOCK, &stop, nullptr );

	cfalsp::removeStaleTempDirs();
	cfalsp::Server server( 0, 1, cfalsp::executableDir() );
	std::thread( [&server, stop] {
		int sig = 0;
		while ( sigwait( &stop, &sig ) != 0 ) {}
		cfalsp::log::info( "signal ", sig, ": stopping" );
		server.terminate();
		// Die of the signal, so the parent sees how the server ended.
		std::signal( sig, SIG_DFL );
		sigset_t one;
		sigemptyset( &one );
		sigaddset( &one, sig );
		pthread_sigmask( SIG_UNBLOCK, &one, nullptr );
		raise( sig );
	} ).detach();
	return server.run();
}
