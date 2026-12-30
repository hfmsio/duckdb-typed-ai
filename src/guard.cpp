#include "typed_ai/guard.hpp"
#include "typed_ai/compat.hpp"
#include "typed_ai/profile.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/config.hpp"

#include <cmath>

namespace duckdb {
namespace typed_ai {

namespace {

Value GlobalSetting(ClientContext &context, const string &name) {
	Value value;
	DBConfig::GetConfig(context).TryGetCurrentSetting(Id(name), value);
	return value;
}

Value SessionSetting(ClientContext &context, const string &name) {
	Value value;
	context.TryGetCurrentSetting(Id(name), value);
	return value;
}

int64_t InRange(const string &name, const Value &value, int64_t low, int64_t high) {
	auto n = value.IsNull() ? low : value.GetValue<int64_t>();
	if (n < low || n > high) {
		throw InvalidInputException("typed_ai: %s must be between %d and %d; it is %d", name, low, high, n);
	}
	return n;
}

double DecimalInRange(const string &name, const Value &value, double low, double high) {
	auto n = value.IsNull() ? low : value.GetValue<double>();
	if (!(n >= low && n <= high)) {
		throw InvalidInputException("typed_ai: %s must be between %s and %s; it is %s", name, to_string(low),
		                            to_string(high), to_string(n));
	}
	return n;
}

std::atomic<uint64_t> next_query_id {1};

} // namespace

OnStop Settings::ReadOnStop(ClientContext &context) {
	auto mode = StringUtil::Lower(SessionSetting(context, "typed_on_stop").ToString());
	if (mode == "error") {
		return OnStop::ERROR;
	}
	if (mode == "null") {
		return OnStop::NULLS;
	}
	if (mode == "row") {
		return OnStop::ROW;
	}
	throw InvalidInputException("typed_ai: typed_on_stop must be 'error', 'null' or 'row'; it is '%s'", mode);
}

LogQuestion Settings::ToLogQuestion(const Value &value) {
	auto mode = StringUtil::Lower(value.ToString());
	if (mode == "full") {
		return LogQuestion::FULL;
	}
	if (mode == "hash") {
		return LogQuestion::HASH;
	}
	if (mode == "off") {
		return LogQuestion::OFF;
	}
	throw InvalidInputException("typed_ai: typed_log_question must be 'full', 'hash' or 'off'; it is '%s'", mode);
}

Settings Settings::Read(ClientContext &context) {
	Settings s;
	s.max_rows =
	    InRange("typed_max_rows", GlobalSetting(context, "typed_max_rows"), 0, NumericLimits<int64_t>::Maximum());
	s.max_input_chars = InRange("typed_max_input_chars", GlobalSetting(context, "typed_max_input_chars"), 1, 10000000);
	s.budget_usd = GlobalSetting(context, "typed_budget_usd").GetValue<double>();
	s.max_output_tokens =
	    InRange("typed_max_output_tokens", GlobalSetting(context, "typed_max_output_tokens"), 1, 100000);
	s.cache_mb = InRange("typed_cache_mb", GlobalSetting(context, "typed_cache_mb"), 0, 1 << 20);
	s.log_rows = InRange("typed_log_rows", GlobalSetting(context, "typed_log_rows"), 0, 1000000);
	s.log_question = ToLogQuestion(GlobalSetting(context, "typed_log_question"));
	s.query_budget_usd =
	    DecimalInRange("typed_query_budget_usd", SessionSetting(context, "typed_query_budget_usd"), 0.0, 1e9);
	auto profile = SessionSetting(context, "typed_profile");
	s.profile_name = profile.IsNull() ? "" : profile.ToString();
	auto text_profile = SessionSetting(context, "typed_text_profile");
	s.text_profile_name = text_profile.IsNull() ? "" : text_profile.ToString();
	auto second_profile = SessionSetting(context, "typed_second_profile");
	s.second_profile_name = second_profile.IsNull() ? "" : second_profile.ToString();
	auto fallback = SessionSetting(context, "typed_fallback");
	for (auto &name : StringUtil::Split(fallback.IsNull() ? "" : fallback.ToString(), ',')) {
		StringUtil::Trim(name);
		if (!name.empty()) {
			s.fallbacks.push_back(name);
		}
	}
	auto tag = SessionSetting(context, "typed_tag");
	s.tag = tag.IsNull() ? "" : tag.ToString();
	s.dry_run = SessionSetting(context, "typed_dry_run").GetValue<bool>();
	s.on_stop = ReadOnStop(context);
	s.batch_size = InRange("typed_batch_size", SessionSetting(context, "typed_batch_size"), 1, 1000);
	s.concurrency = InRange("typed_concurrency", GlobalSetting(context, "typed_concurrency"), 1, 64);
	s.timeout_s = InRange("typed_timeout_s", SessionSetting(context, "typed_timeout_s"), 1, 600);
	s.query_timeout_s = InRange("typed_query_timeout_s", SessionSetting(context, "typed_query_timeout_s"), 0, 86400);
	s.long_rows = SessionSetting(context, "typed_long_rows").GetValue<bool>();
	s.max_retries = InRange("typed_max_retries", SessionSetting(context, "typed_max_retries"), 0, 10);
	s.fail_after = InRange("typed_fail_after", SessionSetting(context, "typed_fail_after"), 0, 1000);
	return s;
}

CacheKey CacheKey::Of(const Profile &profile, const Question &question, const string &input) {
	auto text =
	    profile.provider + '\x1d' + profile.url + '\x1d' + profile.model + '\x1d' + question.Key() + '\x1d' + input;
	auto a = Hash(text.c_str(), text.size());
	text.push_back('\x1c'); // a second, independent hash for the other 64 bits
	return {a, Hash(text.c_str(), text.size())};
}

// ---- DatabaseState ----

static shared_ptr<DatabaseState> SharedDatabaseState(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<DatabaseState>(DatabaseState::ObjectType());
}

DatabaseState &DatabaseState::Get(ClientContext &context) {
	return *SharedDatabaseState(context);
}

bool DatabaseState::Reserve(double usd, double budget) {
	lock_guard<mutex> guard(lock);
	if (counters.spent_usd + counters.reserved_usd + usd > budget) {
		return false;
	}
	counters.reserved_usd += usd;
	return true;
}

void DatabaseState::Settle(double reserved, double actual, const Usage &usage) {
	lock_guard<mutex> guard(lock);
	counters.reserved_usd -= reserved;
	counters.spent_usd += actual;
	counters.input_tokens += usage.input_tokens;
	counters.output_tokens += usage.output_tokens;
}

void DatabaseState::AddDryRun(double usd) {
	lock_guard<mutex> guard(lock);
	counters.dry_run_usd += usd;
}

void DatabaseState::Count(idx_t Counters::*field, idx_t amount) {
	lock_guard<mutex> guard(lock);
	counters.*field += amount;
}

double DatabaseState::EstimateScale(const string &profile) {
	lock_guard<mutex> guard(lock);
	auto it = scales.find(profile);
	return it == scales.end() ? 1.0 : it->second;
}

bool DatabaseState::HasScale(const string &profile) {
	lock_guard<mutex> guard(lock);
	return scales.count(profile) > 0;
}

void DatabaseState::LearnScale(const string &profile, double estimate, double actual) {
	if (estimate <= 0) {
		return;
	}
	lock_guard<mutex> guard(lock);
	auto &scale = scales.emplace(profile, 1.0).first->second;
	scale = MaxValue(1.0, MaxValue(actual / estimate, 0.9 * scale));
}

void DatabaseState::SetLastError(const string &profile, const string &error) {
	lock_guard<mutex> guard(lock);
	counters.last_error = error;
	breakers[profile].last_error = error;
}

string DatabaseState::LastError(const string &profile) {
	lock_guard<mutex> guard(lock);
	return breakers[profile].last_error;
}

void DatabaseState::Log(LogEntry entry, idx_t keep) {
	entry.at = Timestamp::GetCurrentTimestamp();
	lock_guard<mutex> guard(lock);
	entry.id = next_log_id++;
	log.push_back(std::move(entry));
	while (log.size() > keep) {
		log.pop_front();
	}
}

vector<LogEntry> DatabaseState::LogSnapshot() {
	lock_guard<mutex> guard(lock);
	return vector<LogEntry>(log.begin(), log.end());
}

Counters DatabaseState::Snapshot() {
	lock_guard<mutex> guard(lock);
	return counters;
}

bool DatabaseState::Lookup(const CacheKey &key, Answer &out) {
	lock_guard<mutex> guard(lock);
	auto it = entries.find(key);
	if (it == entries.end()) {
		return false;
	}
	out = it->second.answer;
	counters.cache_hits++;
	return true;
}

void DatabaseState::Store(const CacheKey &key, const Answer &answer, uint64_t query_id, idx_t max_bytes) {
	lock_guard<mutex> guard(lock);
	auto bytes = sizeof(Entry) + sizeof(CacheKey) * 3 + answer.choice.size() + answer.model.size() +
	             answer.probabilities.size() * sizeof(double);
	auto it = entries.find(key);
	if (it != entries.end()) {
		cache_bytes -= it->second.bytes; // replaced in place; it keeps its place in the eviction line
		it->second = Entry {answer, query_id, false, bytes};
	} else {
		entries[key] = Entry {answer, query_id, false, bytes};
		pending[query_id].push_back(key);
	}
	cache_bytes += bytes;
	cache_limit = max_bytes;
	EvictTo(max_bytes);
}

void DatabaseState::EvictTo(idx_t max_bytes) {
	// Answers of finished queries go first, oldest first.
	while (cache_bytes > max_bytes && !order.empty()) {
		auto it = entries.find(order.front());
		order.pop_front();
		if (it == entries.end() || it->second.protect) {
			continue; // already gone, or now listed in protected_order
		}
		cache_bytes -= it->second.bytes;
		entries.erase(it);
	}
	// Answers of stopped jobs go last.
	while (cache_bytes > max_bytes && !protected_order.empty()) {
		auto it = entries.find(protected_order.front());
		protected_order.pop_front();
		if (it != entries.end() && it->second.protect) {
			cache_bytes -= it->second.bytes;
			entries.erase(it);
		}
	}
}

void DatabaseState::Protect(const vector<CacheKey> &keys) {
	lock_guard<mutex> guard(lock);
	for (auto &key : keys) {
		auto it = entries.find(key);
		if (it != entries.end() && !it->second.protect) {
			it->second.protect = true;
			protected_order.push_back(key);
		}
	}
}

void DatabaseState::QueryEnded(uint64_t query_id) {
	lock_guard<mutex> guard(lock);
	for (auto &key : pending[query_id]) {
		auto it = entries.find(key);
		if (it != entries.end() && !it->second.protect) {
			order.push_back(key);
		}
	}
	pending.erase(query_id);
	EvictTo(cache_limit);
}

idx_t DatabaseState::CacheEntries() {
	lock_guard<mutex> guard(lock);
	return entries.size();
}

bool DatabaseState::Allow(const string &profile, uint64_t query_id, const std::function<bool()> &give_up,
                          bool &is_probe) {
	is_probe = false;
	unique_lock<mutex> guard(lock);
	while (breakers[profile].probing) {
		if (give_up()) {
			return false;
		}
		changed.wait_for(guard, std::chrono::milliseconds(100));
	}
	auto &b = breakers[profile];
	if (!b.open) {
		return true;
	}
	if (b.opened_in_query == query_id) {
		return false;
	}
	b.probing = true; // a new query gets one probe request before the breaker closes again
	is_probe = true;
	return true;
}

void DatabaseState::DropProbe(const string &profile) {
	lock_guard<mutex> guard(lock);
	breakers[profile].probing = false;
	changed.notify_all();
}

string DatabaseState::Record(const string &profile, bool ok, int64_t fail_after, uint64_t query_id) {
	lock_guard<mutex> guard(lock);
	auto &b = breakers[profile];
	bool was_probe = b.probing;
	bool was_open = b.open;
	b.probing = false;
	if (ok) {
		b.failures = 0;
		b.open = false;
	} else {
		b.failures++;
		if (was_probe || (fail_after > 0 && b.failures >= fail_after)) {
			b.open = true;
			b.opened_in_query = query_id;
		}
	}
	changed.notify_all();
	return b.open == was_open ? "" : b.open ? "paused" : "resumed";
}

bool DatabaseState::BreakerOpen(const string &profile) {
	lock_guard<mutex> guard(lock);
	return breakers[profile].open;
}

bool DatabaseState::AcquireSlot(int64_t limit, const std::function<bool()> &give_up) {
	unique_lock<mutex> guard(lock);
	while (in_flight >= limit) {
		if (give_up()) {
			return false;
		}
		changed.wait_for(guard, std::chrono::milliseconds(100));
	}
	in_flight++;
	return true;
}

void DatabaseState::ReleaseSlot() {
	lock_guard<mutex> guard(lock);
	in_flight--;
	changed.notify_all();
}

// ---- QueryState ----

QueryState &QueryState::Get(ClientContext &context) {
	return *context.registered_state->GetOrCreate<QueryState>("typed_ai");
}

QueryState::~QueryState() {
	Finish(false);
}

void QueryState::QueryBegin(ClientContext &context) {
	lock_guard<mutex> guard(lock);
	Finish(false); // a previous run that never got its QueryEnd
	failures.clear();
	refusals.clear();
	broken.clear();
	current = QuerySummary();
}

void QueryState::QueryEnd(ClientContext &context, optional_ptr<ErrorData> error) {
	lock_guard<mutex> guard(lock);
	if (prepared) {
		last = current;
	}
	Finish(error || !current.stop_reason.empty()); // a stopped job's answers are kept longest, for the rerun
}

void QueryState::Finish(bool protect) {
	if (!prepared) {
		return;
	}
	if (protect) {
		db_state->Protect(paid_keys);
	}
	db_state->QueryEnded(query_id);
	for (auto &entry : unsent) {
		db_state->Log(std::move(entry), idx_t(settings.log_rows));
	}
	unsent.clear();
	paid_keys.clear();
	prepared = false;
	for (auto &role : routes) {
		role.clear();
	}
	db_state.reset();
}

//! The same model, wherever it is served: one address can be written in many ways, and a gateway may put the maker's
//! name in front, as in openai/gpt-4.1-mini.
static bool SameAI(const Profile &a, const Profile &b) {
	auto name = [](const Profile &p) {
		return StringUtil::Lower(p.model.substr(p.model.rfind('/') + 1)); // npos + 1 is 0
	};
	return name(a) == name(b);
}

const Routes &QueryState::Prepare(ClientContext &context, Role role) {
	lock_guard<mutex> guard(lock);
	auto &ready = routes[idx_t(role)];
	if (prepared && !ready.empty()) {
		return ready;
	}
	bool writes = role != Role::JUDGE;
	auto now = prepared ? settings : Settings::Read(context);
	Routes found;
	auto add = [&](const string &name, const string &setting) {
		auto route = make_uniq<Route>();
		route->profile = ResolveProfile(context, name, route->provider, setting);
		route->profile.long_rows = now.long_rows;
		for (auto &other : found) {
			if (other->profile.name == route->profile.name) {
				return;
			}
		}
		// One backup list serves both kinds of work; a backup that cannot write is no use to a writer.
		if (found.empty() || !writes || route->provider->Caps().writes) {
			found.push_back(std::move(route));
		}
	};
	if (role == Role::SECOND_READER) {
		add(now.second_profile_name, "typed_second_profile"); // no backups: one of them could be the first AI
	} else {
		if (writes && !now.text_profile_name.empty()) {
			add(now.text_profile_name, "typed_text_profile");
		} else {
			add(now.profile_name, "typed_profile");
		}
		for (auto &name : now.fallbacks) {
			add(name, "typed_fallback");
		}
	}
	if (role == Role::FIRST_READER && !now.second_profile_name.empty()) {
		unique_ptr<Provider> provider;
		auto second = ResolveProfile(context, now.second_profile_name, provider, "typed_second_profile");
		if (SameAI(found[0]->profile, second)) {
			throw InvalidInputException(
			    "typed_ai: typed_second_profile '%s' is the same AI as '%s' (model '%s'). Name a "
			    "secret with another model, or SET typed_second_profile = ''",
			    second.name, found[0]->profile.name, second.model);
		}
		for (idx_t n = found.size(); n-- > 1;) {
			if (SameAI(found[n]->profile, second)) {
				found.erase(found.begin() + int64_t(n));
			}
		}
	}
	if (!prepared) {
		settings = now;
		query_id = next_query_id++;
		started = std::chrono::steady_clock::now();
		db_state = SharedDatabaseState(context);
		prepared = true;
	}
	ready = std::move(found);
	return ready;
}

void QueryState::Stop(const string &reason, bool by_cap) {
	lock_guard<mutex> guard(lock);
	if (current.stop_reason.empty()) {
		current.stop_reason = reason;
		current.stopped_by_cap = by_cap;
	}
}

string QueryState::StopReason(bool for_check) {
	lock_guard<mutex> guard(lock);
	return for_check && current.stopped_by_cap ? "" : current.stop_reason;
}

double QueryState::SecondsLeft() const {
	if (settings.query_timeout_s == 0) {
		return 1e9;
	}
	auto used = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
	return double(settings.query_timeout_s) - used;
}

idx_t QueryState::TakeRows(idx_t wanted) {
	lock_guard<mutex> guard(lock);
	auto cap = idx_t(settings.max_rows);
	auto granted = current.rows_granted >= cap ? 0 : MinValue(wanted, cap - current.rows_granted);
	current.rows_granted += granted;
	return granted;
}

void QueryState::AddSent(idx_t n) {
	lock_guard<mutex> guard(lock);
	current.rows_sent += n;
}

void QueryState::AddAnswered(const vector<CacheKey> &keys, bool are_rows) {
	lock_guard<mutex> guard(lock);
	current.rows_answered += are_rows ? keys.size() : 0;
	paid_keys.insert(paid_keys.end(), keys.begin(), keys.end());
}

bool QueryState::Reserve(double usd) {
	lock_guard<mutex> guard(lock);
	if (settings.query_budget_usd > 0 && current.spent_usd + current.reserved_usd + usd > settings.query_budget_usd) {
		return false;
	}
	current.reserved_usd += usd;
	return true;
}

void QueryState::Settle(double reserved, double actual) {
	lock_guard<mutex> guard(lock);
	current.reserved_usd -= reserved;
	current.spent_usd += actual;
}

void QueryState::AddByBackup(idx_t n) {
	lock_guard<mutex> guard(lock);
	current.rows_by_backup += n;
}

void QueryState::AddFromCache(idx_t n) {
	lock_guard<mutex> guard(lock);
	current.rows_from_cache += n;
}

void QueryState::RememberFailure(const CacheKey &key, const string &error) {
	lock_guard<mutex> guard(lock);
	failures.emplace(key, error);
}

string QueryState::FailureOf(const CacheKey &key) {
	lock_guard<mutex> guard(lock);
	auto it = failures.find(key);
	return it == failures.end() ? "" : it->second;
}

void QueryState::RememberRefusal(const CacheKey &key, const string &error) {
	lock_guard<mutex> guard(lock);
	refusals.emplace(key, error);
}

string QueryState::RefusalOf(const CacheKey &key) {
	lock_guard<mutex> guard(lock);
	auto it = refusals.find(key);
	return it == refusals.end() ? "" : it->second;
}

void QueryState::CountBroken(const string &profile, const string &error) {
	lock_guard<mutex> guard(lock);
	auto &entry = broken[profile];
	entry.first++;
	entry.second = error;
}

void QueryState::NotBroken(const string &profile) {
	lock_guard<mutex> guard(lock);
	broken.erase(profile);
}

string QueryState::WhyBroken(const string &profile) {
	lock_guard<mutex> guard(lock);
	auto it = broken.find(profile);
	bool enough = it != broken.end() && settings.fail_after > 0 && it->second.first >= settings.fail_after;
	return enough ? it->second.second : "";
}

void QueryState::GiveBackRows(idx_t n) {
	lock_guard<mutex> guard(lock);
	current.rows_granted -= MinValue(n, current.rows_granted);
}

void QueryState::NoteUnsent(LogEntry entry) {
	lock_guard<mutex> guard(lock);
	for (auto &known : unsent) {
		if (known.outcome == entry.outcome && known.error == entry.error && known.profile == entry.profile) {
			known.rows += entry.rows;
			if (known.kind.empty()) { // the query stopped before any row was held back
				known.kind = entry.kind;
				known.question = entry.question;
			}
			return;
		}
	}
	unsent.push_back(std::move(entry));
}

void QueryState::AddSkipped(idx_t n) {
	lock_guard<mutex> guard(lock);
	current.rows_skipped += n;
}

QuerySummary QueryState::Current() {
	lock_guard<mutex> guard(lock);
	return current;
}

QuerySummary QueryState::Last() {
	lock_guard<mutex> guard(lock);
	return last;
}

// ---- checks ----

double EstimateUsd(const Route &route, const vector<Item> &items, double scale) {
	Usage usage;
	usage.input_tokens = route.provider->Caps().overhead_tokens_per_request;
	auto rows = NumberInputs(items);
	idx_t next_row = 0;
	for (idx_t i = 0; i < items.size(); i++) {
		auto &item = items[i];
		bool first = rows[i] == next_row; // a row's further questions do not send it again
		next_row += first ? 1 : 0;
		idx_t chars =
		    (first ? item.Input().size() : 0) + item.question->text.size() + item.question->criteria_json.size();
		for (auto &option : item.question->options) {
			chars += option.size() + 4;
		}
		usage.input_tokens += chars / 4 + 1;
		for (auto list : {&item.photos, &item.question->photos}) {
			for (auto &photo : *list) {
				usage.input_tokens += first || list != &item.photos ? route.provider->PhotoTokens(photo.image) : 0;
			}
		}
		if (item.question->kind == Kind::FILL) {
			chars = item.question->fields.ToString().size() * 5; // sent as a prompt line and a schema per field
			usage.input_tokens += chars / 4;
		}
		// Written answers are priced at the longest allowed, so the budget holds whatever the model writes.
		usage.output_tokens += item.question->Writes() ? item.question->max_output_tokens : 2;
	}
	return route.profile.price.Cost(usage) * scale;
}

void CheckQuestion(const Question &q, const Capabilities &caps, const string &provider) {
	if (q.text.empty()) {
		throw InvalidInputException("typed_ai: the question is empty");
	}
	auto with = provider.empty() ? "" : " with provider '" + provider + "'";
	if (q.kind == Kind::PICK && (q.options.size() < 2 || q.options.size() > caps.max_options)) {
		throw InvalidInputException("typed_ai: typed_pick needs 2 to %d options%s; it got %d", caps.max_options, with,
		                            q.options.size());
	}
	if (q.kind == Kind::SCORE && (q.options.size() < 2 || q.options.size() > caps.max_levels)) {
		throw InvalidInputException("typed_ai: typed_score needs 2 to %d levels%s; it got %d", caps.max_levels, with,
		                            q.options.size());
	}
}

string Money(double usd) {
	if (usd >= 0.01 || usd <= 0) {
		return StringUtil::Format("%.2f", usd);
	}
	// Two significant digits, written out in full, then trailing zeros dropped.
	auto decimals = MinValue<int>(12, 1 - int(std::floor(std::log10(usd))));
	auto text = StringUtil::Format("%.*f", decimals, usd);
	text.erase(text.find_last_not_of('0') + 1);
	return text.back() == '.' ? "0.00" : text;
}

string StopMessage(ClientContext &context, QueryState &qs, const string &reason) {
	auto summary = qs.Current();
	auto spent = DatabaseState::Get(context).Snapshot().spent_usd;
	return StringUtil::Format("typed_ai: %s. %d rows were answered and saved in this query, and $%s has been spent "
	                          "in total. Run the query again to continue: saved answers cost nothing. Requests already "
	                          "in flight when it stopped may still be billed.",
	                          reason, summary.rows_answered, Money(spent));
}

} // namespace typed_ai
} // namespace duckdb
