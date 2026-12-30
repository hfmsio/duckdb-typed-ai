#pragma once

#include "typed_ai/guard.hpp"

namespace duckdb {
namespace typed_ai {

//! The error of a row that a dry run priced.
constexpr const char *DRY_RUN = "dry run: no call made";

//! How one round of asking fits in the whole query.
struct Pass {
	//! Leave refused and unreachable rows marked `try_next`, uncounted, for the caller to retry or report.
	bool has_backup = false;
	//! These rows were already checked and counted against typed_max_rows when they were first asked about.
	bool counted = false;
	//! Questions about an answer, not about a row: they stay out of the query's row counts.
	bool check = false;
};

//! Answers items that missed the cache: checks limits, batches, sends, retries and saves each answer.
//! A row that was not answered gets an Answer whose `error` says why. Throws for setup errors in every mode,
//! and for any stop in 'error' mode. `mode` is the one fixed when the query was planned.
vector<Answer> Run(ClientContext &context, QueryState &qs, const Route &route, OnStop mode, const vector<Item> &items,
                   const vector<CacheKey> &keys, Pass pass);

} // namespace typed_ai
} // namespace duckdb
