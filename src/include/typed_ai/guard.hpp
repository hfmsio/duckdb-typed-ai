#pragma once

#include "duckdb/main/client_context_state.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "typed_ai/provider.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>

namespace duckdb {
namespace typed_ai {

//! What a job shows when it stops partway: an error, NULL rows, or {value, error} pairs.
enum class OnStop : uint8_t { ERROR, NULLS, ROW };

//! How typed_log() keeps the question: its text, only its MD5, or nothing.
enum class LogQuestion : uint8_t { FULL, HASH, OFF };

//! Every setting, read once when a query first calls a typed_ function.
struct Settings {
	// Database-wide limits: read from the global value, so SET SESSION cannot raise them.
	int64_t max_rows;
	int64_t max_input_chars;
	double budget_usd;
	int64_t max_output_tokens;
	int64_t cache_mb;
	int64_t log_rows;
	LogQuestion log_question;
	int64_t concurrency;
	// Per session.
	string profile_name;
	//! For typed_text and typed_fill; empty means profile_name.
	string text_profile_name;
	//! Reads for typed_fill_agreed after the first AI; empty means the first AI reads again itself.
	string second_profile_name;
	//! Backup profiles, in the order they are tried.
	vector<string> fallbacks;
	//! The caller's own label, copied to every log line.
	string tag;
	bool dry_run;
	//! 0 means no limit of its own; budget_usd still holds.
	double query_budget_usd;
	OnStop on_stop;
	int64_t batch_size;
	int64_t timeout_s;
	//! For the whole query, waits and retries included; 0 means no limit.
	int64_t query_timeout_s;
	bool long_rows;
	int64_t max_retries;
	int64_t fail_after;

	static Settings Read(ClientContext &context);
	static OnStop ReadOnStop(ClientContext &context);
	static LogQuestion ToLogQuestion(const Value &value);
};

//! 128-bit fingerprint of (profile, model, question, input). The text itself is never stored.
struct CacheKey {
	hash_t a;
	hash_t b;
	bool operator==(const CacheKey &o) const {
		return a == o.a && b == o.b;
	}
	static CacheKey Of(const Profile &profile, const Question &question, const string &input);
	//! Where a backup's answer is saved: only a rerun with the same first choice and backup finds it.
	CacheKey WithBackup(const CacheKey &backup) const {
		return {CombineHash(a, backup.a), CombineHash(b, backup.b)};
	}
};

struct CacheKeyHash {
	size_t operator()(const CacheKey &k) const {
		return k.a;
	}
};

struct Counters {
	double spent_usd = 0;
	double reserved_usd = 0;
	double dry_run_usd = 0;
	idx_t requests = 0;
	idx_t retries = 0;
	idx_t failures = 0;
	idx_t input_tokens = 0;
	idx_t output_tokens = 0;
	idx_t cache_hits = 0;
	string last_error;
};

//! One line of typed_log(): a request, rows that never went out, or a service paused or resumed. typed_ai never
//! puts a row's text or a key in it.
struct LogEntry {
	//! Counts up by one per line, so a reader can ask for newer lines and see when some were dropped.
	uint64_t id = 0;
	timestamp_t at;
	string tag;
	uint64_t query_id = 0;
	string profile;
	string model;
	//! What was asked: the kind and the question's text.
	string kind;
	string question;
	idx_t rows = 0;
	idx_t rows_answered = 0;
	idx_t rows_refused = 0;
	//! Requests: "answered" (at least one row), "refused", "failed", "cancelled". Rows that never went out:
	//! "skipped", "stopped", "cancelled". The service itself: "paused", "resumed".
	string outcome;
	//! Of the first and the last try.
	int first_status = 0;
	int http_status = 0;
	idx_t attempts = 0;
	//! Waiting for a free slot, before the first try.
	double wait_seconds = 0;
	//! All tries and the waits between them, then the last try alone.
	double seconds = 0;
	double last_try_seconds = 0;
	Usage usage;
	double usd = 0;
	//! Some of `usd` is our estimate: a try was sent, but no bill came back.
	bool usd_is_estimate = false;
	//! The profile that failed these rows before this one.
	string backup_of;
	//! The service's own id for the last try.
	string request_id;
	string error;
};

//! One per database, shared by every connection and cursor: spend, answer cache, breaker, in-flight limit.
class DatabaseState : public ObjectCacheEntry {
public:
	static DatabaseState &Get(ClientContext &context);
	static string ObjectType() {
		return "typed_ai_state";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(); // never evicted by DuckDB
	}

	// Money: a request reserves its estimate first, then settles to the real cost.
	bool Reserve(double usd, double budget);
	void Settle(double reserved, double actual, const Usage &usage);
	void AddDryRun(double usd);
	void Count(idx_t Counters::*field, idx_t amount = 1);
	//! How far real bills ran over the estimate for this profile, at least 1. Rises at once, eases off slowly.
	double EstimateScale(const string &profile);
	bool HasScale(const string &profile);
	void LearnScale(const string &profile, double estimate, double actual);
	void SetLastError(const string &profile, const string &error);
	string LastError(const string &profile);
	//! Keeps the newest `keep` entries.
	void Log(LogEntry entry, idx_t keep);
	vector<LogEntry> LogSnapshot();
	Counters Snapshot();

	// Answer cache. Answers from running queries are never evicted; answers from stopped jobs go last.
	bool Lookup(const CacheKey &key, Answer &out);
	void Store(const CacheKey &key, const Answer &answer, uint64_t query_id, idx_t max_bytes);
	void Protect(const vector<CacheKey> &keys);
	//! Lets a finished query's answers be evicted, and evicts down to the limit.
	void QueryEnded(uint64_t query_id);
	idx_t CacheEntries();

	// Breaker, per profile. Allow() waits while another thread's probe request is out; false when the breaker is
	// open or `give_up` said so while waiting. `is_probe` says this caller now owns the one probe request.
	bool Allow(const string &profile, uint64_t query_id, const std::function<bool()> &give_up, bool &is_probe);
	//! Gives up a probe that was never sent, so other threads stop waiting for it.
	void DropProbe(const string &profile);
	//! Returns "paused" or "resumed" when this outcome changed the breaker, otherwise "".
	string Record(const string &profile, bool ok, int64_t fail_after, uint64_t query_id);
	bool BreakerOpen(const string &profile);

	// Requests in flight across the whole process. False when `give_up` said so while waiting.
	bool AcquireSlot(int64_t limit, const std::function<bool()> &give_up);
	void ReleaseSlot();

private:
	struct Entry {
		Answer answer;
		uint64_t query_id;
		bool protect;
		idx_t bytes;
	};
	struct Breaker {
		int64_t failures = 0;
		bool open = false;
		uint64_t opened_in_query = 0;
		bool probing = false;
		string last_error;
	};

	void EvictTo(idx_t max_bytes);

	mutex lock;
	std::condition_variable changed;
	Counters counters;
	unordered_map<CacheKey, Entry, CacheKeyHash> entries;
	//! Eviction lines, oldest first. A running query's answers wait in `pending` and join `order` when it ends,
	//! so they cannot be evicted and are never rescanned.
	std::deque<CacheKey> order;
	std::deque<CacheKey> protected_order;
	unordered_map<uint64_t, vector<CacheKey>> pending;
	idx_t cache_bytes = 0;
	idx_t cache_limit = 0;
	unordered_map<string, Breaker> breakers;
	unordered_map<string, double> scales;
	int64_t in_flight = 0;
	std::deque<LogEntry> log;
	uint64_t next_log_id = 1;
};

//! Summary of one query's typed_ai work, kept for typed_usage().
struct QuerySummary {
	//! Rows let through by the row cap; a row can be let through and still skipped later, e.g. for budget.
	idx_t rows_granted = 0;
	//! Rows that went out in a request.
	idx_t rows_sent = 0;
	idx_t rows_answered = 0;
	idx_t rows_skipped = 0;
	idx_t rows_by_backup = 0;
	idx_t rows_from_cache = 0;
	double spent_usd = 0;
	double reserved_usd = 0;
	string stop_reason;
	//! The row cap holds back new rows only: checks and further readings of a row let through go on.
	bool stopped_by_cap = false;
};

//! Which AI a question goes to.
struct Route {
	Profile profile;
	unique_ptr<Provider> provider;
};
//! The first choice, then the backups that can do the job.
using Routes = vector<unique_ptr<Route>>;

//! JUDGE decides and WRITE writes. When a second AI is set, typed_fill_agreed reads with FIRST_READER and
//! SECOND_READER, which never share an AI, so a match always comes from two different ones.
enum class Role : uint8_t { JUDGE, WRITE, FIRST_READER, SECOND_READER };

//! One per connection. Holds what the running query has done, and the last finished query's summary.
class QueryState : public ClientContextState {
public:
	static QueryState &Get(ClientContext &context);

	~QueryState() override;
	void QueryBegin(ClientContext &context) override;
	void QueryEnd(ClientContext &context, optional_ptr<ErrorData> error) override;

	//! Reads settings on the first call in a query, and resolves a role's routes the first time they are needed. One
	//! query can use several: one AI writes, another judges what it wrote.
	const Routes &Prepare(ClientContext &context, Role role);

	//! Marks the job stopped; later rows are skipped with this reason and cost nothing.
	void Stop(const string &reason, bool by_cap = false);
	string StopReason(bool for_check = false);
	//! Takes up to `wanted` rows from the per-query cap and returns how many were granted.
	idx_t TakeRows(idx_t wanted);
	void AddSent(idx_t n);
	//! `are_rows`: false for checks of an answer, which are paid for but are not rows.
	void AddAnswered(const vector<CacheKey> &keys, bool are_rows);
	void AddSkipped(idx_t n);
	void AddByBackup(idx_t n);
	void AddFromCache(idx_t n);
	//! Rows that never went out. The log gets one line per query, outcome and reason when the query ends.
	void NoteUnsent(LogEntry entry);
	//! A row whose failure ended the query. DuckDB hides an error raised while it works out fixed values and runs the
	//! call again; the same error must come back then, without paying again.
	void RememberFailure(const CacheKey &key, const string &error);
	//! The remembered error, or empty.
	string FailureOf(const CacheKey &key);
	//! A refused row, for the modes where it does not end the query: asking again in this query would pay again.
	void RememberRefusal(const CacheKey &key, const string &error);
	string RefusalOf(const CacheKey &key);
	//! Setup errors and unreadable replies in a row. After typed_fail_after of them the profile is not asked again in
	//! this query, even when TRY() hides the errors.
	void CountBroken(const string &profile, const string &error);
	void NotBroken(const string &profile);
	string WhyBroken(const string &profile);
	//! Rows that were let through but not answered, because an error ended their block.
	void GiveBackRows(idx_t n);
	//! The query's own spending limit, on top of the database's.
	bool Reserve(double usd);
	void Settle(double reserved, double actual);
	//! Seconds until typed_query_timeout_s ends this query's asking; a very large number without a limit.
	double SecondsLeft() const;
	QuerySummary Current();
	QuerySummary Last();

	uint64_t query_id = 0;
	Settings settings;

private:
	//! Lets this query's answers be evicted. Also runs from QueryBegin and the destructor, so answers are never
	//! stuck if DuckDB skips a QueryEnd.
	void Finish(bool protect);

	mutex lock;
	bool prepared = false;
	std::chrono::steady_clock::time_point started;
	Routes routes[4]; // by Role
	shared_ptr<DatabaseState> db_state;
	QuerySummary current;
	QuerySummary last;
	vector<CacheKey> paid_keys;
	vector<LogEntry> unsent;
	unordered_map<CacheKey, string, CacheKeyHash> failures;
	unordered_map<CacheKey, string, CacheKeyHash> refusals;
	unordered_map<string, pair<int64_t, string>> broken;
};

//! Rough cost in dollars of sending these items in one request, scaled up by what real bills taught us.
double EstimateUsd(const Route &route, const vector<Item> &items, double scale);

//! Checks a question against the provider's limits; throws with the allowed range.
void CheckQuestion(const Question &q, const Capabilities &caps, const string &provider);

//! Dollars with enough digits to be useful: 1.50, 0.0003, 0.00006. Never scientific notation.
string Money(double usd);

//! The message that ends a stopped job in 'error' mode.
string StopMessage(ClientContext &context, QueryState &qs, const string &reason);

} // namespace typed_ai
} // namespace duckdb
