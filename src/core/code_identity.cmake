# Writes the source file of one SFE::CodeIdentity::Code (core/CodeIdentity.h): run by every build (sfe_code_identity,
# engine/src/CMakeLists.txt), as cmake -DSETTINGS=<file> -P code_identity.cmake; the file sets
#   NAME      the constant's name;
#   OUT       the .cpp written, left alone where nothing changed, so nothing is compiled again;
#   ROOTS     the sources the work is written in;
#   FOLLOW    beginnings of paths: of what those include, what lies there is of the code too, and what that includes. What
#             lies elsewhere is not looked at: it is said, by leaving it out, not to decide what the work comes to;
#   INCLUDES  the folders quoted includes are looked for in, besides the including file's own;
#   GROUPS    pairs of a file and the groups of numbers it reads that are not written there as a literal ("Ground *": all
#             that begin so; "-": none, it passes on what others name);
#   READERS   what numbers are read by besides Params, where the application has a name of its own for it: Mine for
#             Mine::value(group, ...) and Mine::bind(group, ...);
#   PORTABLE  on: what the work comes to is the same on every system, and a file of its code that asks its system's library
#             for what each has its own way with is refused, by the line (mathModule/PortableMath.h and PortableRandom.h
#             have them);
#   SALT      what else the code is built by (the compiler).
# A comment on a line of its own does not count, nor do the line endings of a checkout.
cmake_minimum_required(VERSION 3.20)
include("${SETTINGS}")

set(_queue ${ROOTS})
list(JOIN READERS "|" _readers)
if(_readers)
	set(_readers "|${_readers}")
endif()
set(_seen "")
set(_numbers "")
set(_lines "")
while(_queue)
	list(POP_FRONT _queue _file)
	if(_file IN_LIST _seen)
		continue()
	endif()
	if(NOT EXISTS "${_file}")
		message(FATAL_ERROR "code identity ${NAME}: no ${_file}")
	endif()
	list(APPEND _seen "${_file}")
	get_filename_component(_dir "${_file}" DIRECTORY)
	file(READ "${_file}" _text)
	string(REPLACE "\r" "" _text "${_text}")
	string(REGEX REPLACE "\n[ \t]*//[^\n]*" "" _text "\n${_text}")
	string(SHA256 _hash "${_text}")
	# Not seen here: a walk over a hash table, and two draws in one expression, whose order is each library's and compiler's.
	if(PORTABLE)
		string(REGEX MATCHALL "std::((a?sin|a?cos|a?tan|atan2|exp|exp2|expm1|log|log2|log10|log1p|pow|cbrt|hypot|lerp|sinh|cosh|tanh|erf|shuffle)\\(|[a-z_]+_distribution|sort\\([^\n;]*,[^\n;]*,)" _own "${_text}")
		if(_own)
			list(REMOVE_DUPLICATES _own)
			list(JOIN _own ", " _own)
			message(FATAL_ERROR "code identity ${NAME}: ${_file} has ${_own}: each system's library has its own way with it, and "
				"what this comes to must be the same on every one: Math::Portable (mathModule/PortableMath.h, PortableRandom.h), stable_sort")
		endif()
	endif()
	# By its path in its include folder: the same sources in another checkout are the same code.
	set(_shown "${_file}")
	foreach(_base IN LISTS INCLUDES)
		string(FIND "${_file}" "${_base}/" _at)
		if(_at EQUAL 0)
			string(LENGTH "${_base}/" _length)
			string(SUBSTRING "${_file}" ${_length} -1 _shown)
			break()
		endif()
	endforeach()
	list(APPEND _lines "${_shown} ${_hash}")

	# The groups of numbers it reads.
	string(REGEX MATCHALL "(Params${_readers})::(value|bind)\\([ \t\n]*\"[^\"\n;]*\"" _calls "${_text}")
	foreach(_call IN LISTS _calls)
		string(REGEX REPLACE "^[^\"]*\"([^\"]*)\"$" "\\1" _group "${_call}")
		list(APPEND _numbers "${_group}")
	endforeach()
	string(REGEX MATCHALL "(Params${_readers})::(value|bind)\\([ \t\n]*[^\" \t\n]" _unnamed "${_text}")
	list(FIND GROUPS "${_file}" _at)
	if(NOT _at EQUAL -1)
		math(EXPR _at "${_at} + 1")
		list(GET GROUPS ${_at} _group)
		if(NOT _group STREQUAL "-")
			list(APPEND _numbers "${_group}")
		endif()
	elseif(_unnamed)
		message(FATAL_ERROR "code identity ${NAME}: ${_file} reads numbers of a group it does not name in place: say which (GROUPS)")
	endif()

	# What it includes, and the .cpp of a header.
	set(_next "")
	string(REGEX MATCHALL "\n[ \t]*#[ \t]*include[ \t]*\"[^\"\n;]+\"" _included "${_text}")
	foreach(_line IN LISTS _included)
		string(REGEX REPLACE "^[^\"]*\"([^\"]*)\"$" "\\1" _path "${_line}")
		set(_bases "${_dir}" ${INCLUDES})
		foreach(_base IN LISTS _bases)
			if(EXISTS "${_base}/${_path}")
				# By its letters alone: looked up on the disk, a folder told by its short name (RUNNER~1) would come out by its
				# long one, and the file as none of FOLLOW's.
				cmake_path(SET _found NORMALIZE "${_base}/${_path}")
				list(APPEND _next "${_found}")
				break()
			endif()
		endforeach()
	endforeach()
	if(_file MATCHES "\\.h$")
		string(REGEX REPLACE "\\.h$" ".cpp" _source "${_file}")
		if(EXISTS "${_source}")
			list(APPEND _next "${_source}")
		endif()
	endif()
	foreach(_path IN LISTS _next)
		foreach(_place IN LISTS FOLLOW)
			string(FIND "${_path}" "${_place}" _at)
			if(_at EQUAL 0)
				list(APPEND _queue "${_path}")
				break()
			endif()
		endforeach()
	endforeach()
endwhile()

list(SORT _lines)
list(JOIN _lines "\n" _all)
string(SHA256 _hash "${SALT}\n${_all}")
string(SUBSTRING "${_hash}" 0 32 _hash)
list(REMOVE_DUPLICATES _numbers)
list(SORT _numbers)
set(_groups "")
foreach(_group IN LISTS _numbers)
	string(APPEND _groups "\t\t\"${_group}\",\n")
endforeach()
list(LENGTH _numbers _many)
set(_files "")
foreach(_line IN LISTS _lines)
	string(REGEX REPLACE " [0-9a-f]+$" "" _path "${_line}")
	string(APPEND _files "//   ${_path}\n")
endforeach()

set(_out "// Written by the build (core/code_identity.cmake). The code of \"${NAME}\":\n${_files}#include <array>\n\n#include \"core/CodeIdentity.h\"\n
#ifdef NDEBUG
#define SFE_CODE_IDENTITY_BUILD \"\"
#else
#define SFE_CODE_IDENTITY_BUILD \" debug\"
#endif

namespace SFE::CodeIdentity {
	static constexpr std::array<std::string_view, ${_many}> kNumbers{ {
${_groups}	} };
	extern const Code ${NAME};
	const Code ${NAME}{ \"${_hash}\" SFE_CODE_IDENTITY_BUILD, kNumbers };
}
")
set(_was "")
if(EXISTS "${OUT}")
	file(READ "${OUT}" _was)
endif()
if(NOT _was STREQUAL _out)
	file(WRITE "${OUT}" "${_out}")
endif()
