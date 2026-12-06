#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace cfalsp {

// `cfa-lsp format`: runs the formatter on files from the shell. `args` are
// the arguments after "format". Returns the exit status: 0 when done, 1 when
// --check found files that would change, 2 on a bad argument or a file it
// couldn't read or write.
int formatCommand( const std::vector<std::string> & args, std::istream & in, std::ostream & out, std::ostream & err );

extern const char * const formatUsage;

} // namespace cfalsp
