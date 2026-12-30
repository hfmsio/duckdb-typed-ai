#define DUCKDB_EXTENSION_MAIN

#include "typed_ai_extension.hpp"
#include "typed_ai/compat.hpp"
#include "typed_ai/functions.hpp"
#include "typed_ai/guard.hpp"
#include "typed_ai/profile.hpp"

#include "duckdb/common/enums/set_scope.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

//! Rejects a bad typed_on_stop when it is SET, not later when a query uses it.
static void CheckOnStop(ClientContext &, SetScope, Value &parameter) {
	auto mode = StringUtil::Lower(parameter.ToString());
	if (mode != "error" && mode != "null" && mode != "row") {
		throw InvalidInputException("typed_ai: typed_on_stop must be 'error', 'null' or 'row'; got '%s'", mode);
	}
}

static void CheckLogQuestion(ClientContext &, SetScope, Value &parameter) {
	typed_ai::Settings::ToLogQuestion(parameter);
}

static void LoadInternal(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	auto global = [&](const string &name, const string &description, const Value &value,
	                  set_option_callback_t check = nullptr) {
		config.AddExtensionOption(typed_ai::Id(name), description, value.type(), value, check, SetScope::GLOBAL);
	};
	auto session = [&](const string &name, const string &description, const Value &value,
	                   set_option_callback_t check = nullptr) {
		config.AddExtensionOption(typed_ai::Id(name), description, value.type(), value, check, SetScope::SESSION);
	};

	// Limits: one value for the whole database, so a new connection or cursor cannot raise them.
	global("typed_max_rows", "Most rows one query may send to the model; cached rows are free", Value::BIGINT(1000));
	global("typed_budget_usd", "Most dollars this database may spend, counted since the extension loaded",
	       Value::DOUBLE(1.0));
	global("typed_max_input_chars",
	       "Longest input value, in bytes (an accented letter is 2 or more); longer values are refused, never cut",
	       Value::BIGINT(20000));
	global("typed_max_output_tokens", "Longest answer typed_text and typed_fill may write; a longer one fails its row",
	       Value::BIGINT(500));
	global("typed_cache_mb", "Memory, in MB, for saved answers", Value::BIGINT(256));
	global("typed_concurrency", "Most requests sent at the same time", Value::BIGINT(4));

	global("typed_log_rows", "Lines typed_log() remembers; the oldest go first, 0 keeps none", Value::BIGINT(1000));
	global(
	    "typed_log_question",
	    "How typed_log() keeps the question: 'full' text, 'hash' (its md5) or 'off'. Every connection can read the log",
	    Value("full"), CheckLogQuestion);

	// Knobs: per session.
	session("typed_query_budget_usd",
	        "Most dollars one query may spend, inside typed_budget_usd; 0 means no limit of its own", Value::DOUBLE(0));
	session("typed_profile",
	        "Name of the typed_ai secret to use; empty picks the only one, or Jev from TYPESAFE_API_KEY", Value(""));
	session("typed_text_profile",
	        "Name of the typed_ai secret typed_text and typed_fill use; empty means the same one as typed_profile",
	        Value(""));
	session("typed_second_profile",
	        "Name of a typed_ai secret with another model for typed_fill_agreed: two different AIs must then agree; "
	        "empty means one AI reads again",
	        Value(""));
	session("typed_fallback",
	        "Backup typed_ai secrets, in order, e.g. 'google, jev': a row the first AI refuses, or cannot be reached "
	        "for, is sent to the next",
	        Value(""));
	session("typed_tag", "Your own label, such as a request id; typed_log() shows it on every line", Value(""));
	session("typed_dry_run", "Price queries and call nothing; results are NULL", Value::BOOLEAN(false));
	session("typed_on_stop",
	        "What a stopped job shows: 'error' fails the query, 'null' leaves answers empty, 'row' adds the reason to "
	        "each row",
	        Value("error"), CheckOnStop);
	session("typed_batch_size", "Rows per request, up to the provider's limit", Value::BIGINT(10));
	session("typed_timeout_s", "Whole seconds to wait for each try; the request is dropped after that",
	        Value::BIGINT(30));
	session(
	    "typed_query_timeout_s",
	    "Most seconds one query may spend asking, waits and retries included; rows left over are skipped. 0 means no "
	    "limit",
	    Value::BIGINT(0));
	session("typed_long_rows",
	        "Let Jev read a single row of up to 262,000 tokens, not 32,000; slower, and may be less accurate",
	        Value::BOOLEAN(false));
	session("typed_max_retries", "Extra tries when the AI service is busy, down or drops the connection",
	        Value::BIGINT(3));
	session("typed_fail_after",
	        "Stop asking for the rest of the query after this many failed requests in a row; 0 never stops",
	        Value::BIGINT(3));

	typed_ai::RegisterSecretType(loader);
	typed_ai::RegisterFunctions(loader);
}

void TypedAiExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string TypedAiExtension::Name() {
	return "typed_ai";
}

std::string TypedAiExtension::Version() const {
#ifdef EXT_VERSION_TYPED_AI
	return EXT_VERSION_TYPED_AI;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(typed_ai, loader) {
	duckdb::LoadInternal(loader);
}
}
