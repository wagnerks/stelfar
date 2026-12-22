#include "CodeIdentity.h"

#include "core/Params.h"

namespace SFE::CodeIdentity {
	std::string of(const Code& code) {
		std::string text(code.sources);
		text += '\n';
		text += Params::snapshot(code.numbers);
		return text;
	}
}
