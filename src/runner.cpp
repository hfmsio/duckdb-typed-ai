#include "typed_ai/runner.hpp"
#include "typed_ai/json.hpp"

#include "duckdb/common/crypto/md5.hpp"
#include "duckdb/common/http_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <thread>

namespace duckdb {
namespace typed_ai {

namespace {

struct HttpResult {
	int status = 0;
	string body;
	string transport_error;
	double retry_after_s = -1;
	string request_id;
	//! The request may have reached the service, so it may be billed even though no reply came back.
	bool maybe_sent = false;
};

//! Errors raised before any of the request is sent, in the words of httpfs's two HTTP clients.
bool NeverConnected(const string &error) {
	for (auto text : {"onnect to server", "resolve", "establish connection", "Connection timed out", "SSL"}) {
		if (StringUtil::Contains(error, text)) {
			return true;
		}
	}
	return false;
}

//! One POST through DuckDB's HTTP layer (httpfs supplies HTTPS and POST). DuckDB's own retries are off:
//! we retry here so we can honour Retry-After and count every attempt.
HttpResult Post(ClientContext &context, const HttpCall &call, int64_t timeout_s) {
	HttpResult result;
	try {
		auto &http = HTTPUtil::Get(*context.db);
		auto params = http.InitializeParameters(context, call.url);
		params->timeout = uint64_t(timeout_s);
		params->retries = 0;
		HTTPHeaders headers;
		for (auto &header : call.headers) {
			headers.Insert(header.first, header.second);
		}
		PostRequestInfo info(call.url, headers, *params, const_data_ptr_cast(call.body.data()), call.body.size());
		info.try_request = true;
		auto response = http.Request(info);
		if (response->HasRequestError()) {
			result.transport_error = response->GetRequestError();
			result.maybe_sent = !NeverConnected(result.transport_error);
			return result;
		}
		result.status = int(response->status);
		result.body = info.buffer_out.empty() ? response->body : info.buffer_out;
		if (response->HasHeader("Retry-After")) {
			result.retry_after_s = std::atof(response->GetHeaderValue("Retry-After").c_str());
		}
		for (auto name : {"x-request-id", "x-typesafe-request-id"}) {
			if (response->HasHeader(name)) {
				result.request_id = response->GetHeaderValue(name);
				break;
			}
		}
	} catch (std::exception &e) {
		result.transport_error = e.what();
	}
	return result;
}

//! Sleeps in short steps so Ctrl-C is not held up. Returns false when interrupted.
bool Sleep(ClientContext &context, double seconds) {
	for (double waited = 0; waited < seconds; waited += 0.05) {
		if (context.IsInterrupted()) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	return !context.IsInterrupted();
}

double Jitter() {
	thread_local std::mt19937 engine(std::random_device {}());
	return std::uniform_real_distribution<double>(0.75, 1.0)(engine);
}

double SecondsSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

//! Runs before text is cut short: half a key would no longer be found.
string WithoutKey(string text, const Profile &profile) {
	// A placeholder key for a local server, such as "x", would blank out ordinary letters.
	return profile.api_key.size() < 8 ? text : StringUtil::Replace(text, profile.api_key, "[key]");
}

//! Makes text from outside fit to show: without the key, wherever a service repeats it, or the URL's query part.
string Scrub(string text, const Profile &profile, idx_t max_bytes = 10000) {
	auto query = profile.url.find('?');
	if (query != string::npos) {
		text = StringUtil::Replace(text, profile.url, profile.url.substr(0, query));
	}
	return Clip(WithoutKey(std::move(text), profile), max_bytes);
}

struct Sent {
	Sent() : ok(false), setup_error(false), row_error(false) {
	}
	Sent(bool ok, bool setup_error, string error, string body)
	    : ok(ok), setup_error(setup_error), row_error(false), error(std::move(error)), body(std::move(body)) {
	}
	bool ok;
	//! A failure no retry can fix (bad key, bad request): it stops the query in every mode.
	bool setup_error;
	//! The provider refused these rows themselves (too big, bad photo): only they fail, outside 'error' mode.
	bool row_error;
	string error;
	string body;
	//! The query was cancelled: nobody's fault, so it must not count against the service.
	bool cancelled = false;
	//! The query's own time ran out while it waited; also nobody's fault.
	bool out_of_time = false;
	//! Tries with no reply that may still be billed; each was charged at the estimate.
	idx_t unbilled_tries = 0;
	// For the log.
	int first_status = 0;
	int status = 0;
	idx_t attempts = 0;
	double wait_seconds = 0;
	double seconds = 0;
	double last_try_seconds = 0;
	string request_id;
	//! The service's whole complaint, where `error` holds a short one.
	string detail;
};

string OutOfTime(const Settings &settings) {
	return StringUtil::Format("this query's time limit of %d s reached (typed_query_timeout_s)",
	                          settings.query_timeout_s);
}

Sent SendWithRetries(ClientContext &context, QueryState &qs, const Route &route, DatabaseState &db,
                     const HttpCall &call, double estimate) {
	auto &s = qs.settings;
	auto start = std::chrono::steady_clock::now();
	HttpResult r;
	idx_t attempts = 0, unbilled = 0;
	int first_status = 0;
	double last_try = 0;
	auto finish = [&](Sent sent) {
		sent.first_status = first_status;
		sent.status = r.status;
		sent.attempts = attempts;
		sent.unbilled_tries = unbilled;
		sent.seconds = SecondsSince(start);
		sent.last_try_seconds = last_try;
		sent.request_id = Scrub(r.request_id, route.profile, 200);
		return sent;
	};
	auto cancelled = [&]() {
		Sent sent(false, false, "the query was cancelled", "");
		sent.cancelled = true;
		return finish(std::move(sent));
	};
	auto out_of_time = [&]() {
		Sent sent(false, false, OutOfTime(s), "");
		sent.out_of_time = true;
		return finish(std::move(sent));
	};
	db.Count(&Counters::requests);
	for (int64_t attempt = 0;; attempt++) {
		auto try_start = std::chrono::steady_clock::now();
		r = Post(context, call, MinValue(s.timeout_s, int64_t(std::ceil(MaxValue(1.0, qs.SecondsLeft())))));
		last_try = SecondsSince(try_start);
		if (attempts++ == 0) {
			first_status = r.status;
		}
		if (r.transport_error.empty() && r.status >= 200 && r.status < 300) {
			return finish(Sent(true, false, "", std::move(r.body)));
		}
		if (r.maybe_sent) {
			// Charged at once, on top of what is reserved for the next try, so the budgets see every try.
			unbilled++;
			db.Settle(0, estimate, Usage());
			qs.Settle(0, estimate);
		}
		auto body = Scrub(r.body, route.profile);
		auto lost = Scrub(r.transport_error, route.profile);
		auto url = call.url.substr(0, call.url.find('?'));
		auto what = lost.empty() ? StringUtil::Format("HTTP %d from %s: %s", r.status, url, Clip(body, 300))
		                         : StringUtil::Format("could not reach %s: %s", url, lost);
		auto detail = lost.empty() ? body : lost;
		if (lost.empty() && route.provider->KeyRejected(r.status, r.body)) {
			// Services repeat part of a rejected key in their reply, so none of the reply is kept.
			return finish(Sent(false, true,
			                   StringUtil::Format("typed_ai: the API key was rejected (HTTP %d); check the secret for "
			                                      "profile '%s'",
			                                      r.status, route.profile.name),
			                   ""));
		}
		bool retryable = !lost.empty() || r.status == 408 || r.status == 429 || r.status >= 500;
		if (!retryable) {
			bool row_error = route.provider->RowRejected(r.status, r.body);
			what += route.provider->Advice(route.profile, r.body);
			Sent refused(false, !row_error, row_error ? what : "typed_ai: " + what, "");
			refused.row_error = row_error;
			refused.detail = detail;
			return finish(std::move(refused));
		}
		if (context.IsInterrupted()) {
			return cancelled();
		}
		if (qs.SecondsLeft() <= 0) {
			return out_of_time();
		}
		bool can_pay = db.Reserve(0, s.budget_usd) && qs.Reserve(0);
		if (attempt >= s.max_retries || !can_pay) {
			Sent failed(false, false,
			            StringUtil::Format("%s (%d attempts%s)", what, attempt + 1,
			                               can_pay ? "" : ", no budget left for another"),
			            "");
			failed.detail = detail;
			return finish(std::move(failed));
		}
		auto wait = r.retry_after_s >= 0 ? MinValue(r.retry_after_s, 30.0)
		                                 : MinValue(0.5 * std::pow(2.0, double(attempt)), 5.0) * Jitter();
		db.Count(&Counters::retries);
		if (!Sleep(context, MinValue(wait, qs.SecondsLeft()))) {
			return cancelled();
		}
		if (qs.SecondsLeft() <= 0) {
			return out_of_time();
		}
	}
}

//! Holds one of the process-wide request slots until it goes out of scope.
struct SlotGuard {
	SlotGuard(DatabaseState &db, int64_t limit, const std::function<bool()> &give_up)
	    : db(db), held(db.AcquireSlot(limit, give_up)) {
	}
	~SlotGuard() {
		if (held) {
			db.ReleaseSlot();
		}
	}
	DatabaseState &db;
	bool held;
};

string RowCapMessage(int64_t cap) {
	return StringUtil::Format(
	    "typed_ai: this query would send more than %d rows to the model (typed_max_rows). To allow more: "
	    "SET typed_max_rows = N. To try a few rows first, limit them before judging: "
	    "FROM (SELECT * FROM t LIMIT 10) t WHERE typed_is(...). A LIMIT after a typed_ filter does not keep "
	    "the number of rows low, because DuckDB reads blocks of 2,048 rows on every thread.",
	    cap);
}

//! What a batch holds between asking and sending: a budget reservation and maybe the breaker's probe. Released
//! on scope exit unless the batch settled them, so no error path can leak money or wedge the breaker.
struct Claim {
	Claim(DatabaseState &db, QueryState &qs, const string &profile) : db(db), qs(qs), profile(profile) {
	}
	~Claim() {
		if (reserved) {
			db.Settle(estimate, 0, Usage());
			qs.Settle(estimate, 0);
		}
		if (is_probe) {
			db.DropProbe(profile);
		}
	}
	//! The batch settled its reservation and recorded its outcome itself.
	void Handled() {
		reserved = false;
		is_probe = false;
	}
	DatabaseState &db;
	QueryState &qs;
	const string &profile;
	double estimate = 0;
	bool reserved = false;
	bool is_probe = false;
};

//! For the log: rows that went out have a line of their own already.
enum class Went : uint8_t { OUT, NOWHERE };

const char *const CANCELLED = "the query was cancelled";

string QuestionForLog(const string &question, LogQuestion mode) {
	if (mode == LogQuestion::FULL) {
		return question;
	}
	if (mode == LogQuestion::OFF) {
		return "";
	}
	MD5Context md5;
	md5.Add(question);
	return md5.FinishHex();
}

//! A log line with who was asked and what, for these rows. Without rows the question stays empty.
LogEntry EntryAbout(QueryState &qs, const Route &route, const vector<Item> &items) {
	LogEntry entry;
	entry.query_id = qs.query_id;
	entry.tag = qs.settings.tag;
	entry.profile = route.profile.name;
	entry.model = route.profile.model;
	entry.rows = items.size();
	if (items.empty()) {
		return entry;
	}
	entry.backup_of = items[0].backup_of ? *items[0].backup_of : "";
	auto &first = *items[0].question;
	entry.kind = KindName(first.kind);
	entry.question = QuestionForLog(first.text, qs.settings.log_question);
	for (auto &item : items) {
		if (item.question->text != first.text) {
			entry.question += " (and other questions)";
			break;
		}
	}
	return entry;
}

void LogUnsent(QueryState &qs, const Route &route, const vector<Item> &items, const string &outcome,
               const string &reason) {
	auto entry = EntryAbout(qs, route, items);
	entry.outcome = outcome;
	entry.error = reason;
	qs.NoteUnsent(std::move(entry));
}

//! Sends the batches of one block of rows, from one or more threads. Each step either moves a batch on or
//! marks its rows skipped with the reason; nothing here throws, so worker threads stay safe.
class BatchSender {
public:
	BatchSender(ClientContext &context, QueryState &qs, const Route &route, OnStop mode, const vector<Item> &items,
	            const vector<CacheKey> &keys, Pass pass, vector<Answer> &answers)
	    : context(context), qs(qs), route(route), db(DatabaseState::Get(context)), mode(mode), items(items), keys(keys),
	      pass(pass), answers(answers), profile(route.profile), settings(qs.settings) {
	}

	void Send(const vector<idx_t> &batch) {
		try {
			SendOrSkip(batch);
		} catch (std::exception &e) {
			SetFatal(batch, ErrorData(e).RawMessage());
			Skip(batch, "the query failed");
		}
	}

	//! A setup error from any thread; it stops the query in every mode.
	string Fatal() {
		lock_guard<mutex> guard(fatal_lock);
		return fatal;
	}

private:
	//! `resend`: these rows are already counted as sent; they go again, one by one.
	void SendOrSkip(const vector<idx_t> &batch, bool resend = false) {
		auto reason = WhyNotSend();
		if (!reason.empty()) {
			return Skip(batch, reason);
		}
		auto batch_items = ItemsOf(batch);
		auto call = route.provider->Build(profile, batch_items); // built before any money is reserved
		auto scale = db.EstimateScale(profile.name);
		auto estimate = EstimateUsd(route, batch_items, scale);

		if (!qs.Reserve(estimate)) {
			return StopAndSkip(batch, StringUtil::Format("this query's budget of $%s reached (typed_query_budget_usd)",
			                                             Money(settings.query_budget_usd)));
		}
		if (!db.Reserve(estimate, settings.budget_usd)) {
			qs.Settle(estimate, 0);
			return StopAndSkip(
			    batch, StringUtil::Format("budget of $%s reached (typed_budget_usd)", Money(settings.budget_usd)));
		}
		auto queued = std::chrono::steady_clock::now();
		Claim claim(db, qs, profile.name);
		claim.estimate = estimate;
		claim.reserved = true;
		auto give_up = [&]() {
			return context.IsInterrupted() || qs.SecondsLeft() <= 0;
		};
		if (!db.Allow(profile.name, qs.query_id, give_up, claim.is_probe)) {
			if (context.IsInterrupted()) {
				return Skip(batch, CANCELLED);
			}
			if (qs.SecondsLeft() <= 0) {
				return StopAndSkip(batch, OutOfTime(settings));
			}
			auto why = StringUtil::Format("provider failing since %d requests in a row failed (last: %s)",
			                              settings.fail_after, db.LastError(profile.name));
			return pass.has_backup ? Skip(batch, why, Went::NOWHERE, true) : StopAndSkip(batch, why);
		}

		Sent sent;
		{
			SlotGuard slot(db, settings.concurrency, give_up);
			if (!slot.held) { // the claim releases the reservation and probe
				return context.IsInterrupted() ? Skip(batch, CANCELLED) : StopAndSkip(batch, OutOfTime(settings));
			}
			if (!resend && !pass.counted) {
				qs.AddSent(batch.size());
			}
			auto waited = SecondsSince(queued);
			sent = SendWithRetries(context, qs, route, db, call, estimate);
			sent.wait_seconds = waited;
		}
		// the claim releases the reservation and probe; the breaker is left as it was
		if (sent.cancelled || sent.out_of_time) {
			auto entry = EntryFor(batch_items, sent, estimate);
			entry.outcome = "cancelled";
			entry.error = sent.error;
			db.Log(std::move(entry), idx_t(settings.log_rows));
			if (sent.out_of_time) {
				Stop(sent.error);
			}
			return Skip(batch, sent.error, Went::OUT);
		}
		claim.Handled(); // from here each path settles and records itself
		if (!sent.ok) {
			return OnFailed(batch, batch_items, estimate, sent);
		}
		OnAnswered(batch, batch_items, estimate, scale, sent);
	}

	//! Empty when the batch may go out; otherwise why it may not.
	string WhyNotSend() {
		if (!Fatal().empty()) {
			return "the query failed";
		}
		if (context.IsInterrupted()) {
			return CANCELLED;
		}
		auto stopped = qs.StopReason(pass.check);
		if (stopped.empty() && qs.SecondsLeft() <= 0) {
			stopped = OutOfTime(settings);
			Stop(stopped);
		}
		return stopped;
	}

	void OnFailed(const vector<idx_t> &batch, const vector<Item> &batch_items, double estimate, const Sent &sent) {
		db.Settle(estimate, 0, Usage());
		qs.Settle(estimate, 0);
		auto entry = EntryFor(batch_items, sent, estimate);
		entry.outcome = sent.row_error ? "refused" : "failed";
		// A refused request with several items is split below, and each refused item then gets its own line.
		entry.rows_refused = sent.row_error && batch.size() == 1 ? 1 : 0;
		entry.error = sent.detail.empty() ? sent.error : sent.detail;
		db.Log(std::move(entry), idx_t(settings.log_rows));
		if (sent.row_error && batch.size() > 1) {
			// One row may have spoiled the request, or a row's questions may be too much together: ask each row alone,
			// then each of its questions, so whatever can be answered is.
			Record(true);
			auto rows = NumberInputs(batch_items);
			bool one_row = *std::max_element(rows.begin(), rows.end()) == 0;
			vector<vector<idx_t>> alone;
			for (idx_t j = 0; j < batch.size(); j++) {
				auto part = one_row ? j : rows[j];
				alone.resize(MaxValue<idx_t>(alone.size(), part + 1));
				alone[part].push_back(batch[j]);
			}
			for (auto &row : alone) {
				SendOrSkip(row, true);
			}
			return;
		}
		// A refused row means the service is up: it must not count towards stopping the query, or a few bad rows
		// would keep every row after them from being sent, on this run and every rerun.
		// Nor does a setup error, which stops the query itself: with the breaker open, DuckDB's second run of a call
		// with fixed values would quietly return NULL.
		Record(sent.row_error || sent.setup_error);
		db.SetLastError(profile.name, sent.error);
		if (sent.setup_error) {
			qs.CountBroken(profile.name, sent.error);
			SetFatal(batch, sent.error);
		} else {
			db.Count(&Counters::failures);
			if (pass.has_backup) {
				return Skip(batch, sent.error, Went::OUT, true);
			}
			if (mode == OnStop::ERROR && sent.row_error) {
				SetFatal(batch, "typed_ai: " + sent.error);
			} else if (mode == OnStop::ERROR) {
				Stop(sent.error);
			}
		}
		Skip(batch, sent.error, Went::OUT);
	}

	void OnAnswered(const vector<idx_t> &batch, const vector<Item> &batch_items, double estimate, double scale,
	                const Sent &sent) {
		auto entry = EntryFor(batch_items, sent, estimate);
		Usage usage;
		vector<Answer> got;
		try {
			got = route.provider->Parse(sent.body, batch_items, usage);
		} catch (std::exception &e) {
			auto error = ParseError(sent.body, batch_items);
			db.Settle(estimate, estimate, Usage()); // it was sent, so assume it was billed
			qs.Settle(estimate, estimate);
			entry.outcome = "failed";
			entry.usd += estimate;
			entry.usd_is_estimate = true;
			entry.error = error;
			db.Log(std::move(entry), idx_t(settings.log_rows));
			Record(true);
			qs.CountBroken(profile.name, error);
			SetFatal(batch, error);
			return Skip(batch, "the query failed", Went::OUT);
		}
		qs.NotBroken(profile.name);
		// Every request has input, so no tokens means the server did not say: assume the estimate.
		bool no_bill = usage.input_tokens == 0 && usage.output_tokens == 0 && estimate > 0;
		auto actual = no_bill ? estimate : profile.price.Cost(usage);
		db.Settle(estimate, actual, usage);
		qs.Settle(estimate, actual);
		entry.rows_answered = got.size();
		entry.model = got.empty() || got[0].model.empty() ? entry.model : got[0].model;
		entry.usage = usage;
		entry.usd += actual;
		entry.usd_is_estimate = entry.usd_is_estimate || no_bill;
		for (auto &answer : got) {
			if (!answer.error.empty()) {
				entry.rows_answered--;
				entry.rows_refused++;
				entry.error = answer.error = Scrub(answer.error, profile);
			}
		}
		entry.outcome = entry.rows_answered > 0 ? "answered" : "refused";
		db.Log(std::move(entry), idx_t(settings.log_rows));
		db.LearnScale(profile.name, estimate / scale, actual);
		Record(true);

		auto caps = route.provider->Caps();
		vector<CacheKey> paid;
		for (idx_t j = 0; j < batch.size(); j++) {
			auto i = batch[j];
			got[j].calibrated = caps.calibrated;
			got[j].confidence_means = caps.confidence_means;
			answers[i] = got[j];
			if (!got[j].error.empty()) {      // refused: paid for, but there is no answer to save
				if (!got[j].choice.empty()) { // for the caller only; the log must not quote the row
					answers[i].error += " (it wrote: " + Scrub(got[j].choice, profile, 200) + ")";
					answers[i].choice.clear();
				}
				if (pass.has_backup) {
					answers[i].try_next = true;
					continue;
				}
				if (mode == OnStop::ERROR) {
					SetFatal({i}, "typed_ai: " + answers[i].error, "typed_ai: " + got[j].error);
				} else {
					qs.RememberRefusal(keys[i], answers[i].error);
				}
				AddSkipped(1);
				continue;
			}
			db.Store(keys[i], got[j], qs.query_id, idx_t(settings.cache_mb) << 20);
			paid.push_back(keys[i]);
		}
		qs.AddAnswered(paid, !pass.check);
	}

	//! Why a reply cannot be read, without the key. The provider quotes and cuts the reply itself, so it reads it again
	//! with the key already out.
	string ParseError(const string &body, const vector<Item> &batch_items) {
		try {
			Usage usage;
			route.provider->Parse(WithoutKey(body, profile), batch_items, usage);
		} catch (std::exception &e) {
			return Scrub(ErrorData(e).RawMessage(), profile);
		}
		return "typed_ai: the reply could not be read";
	}

	vector<Item> ItemsOf(const vector<idx_t> &batch) {
		vector<Item> result;
		for (auto i : batch) {
			result.push_back(items[i]);
		}
		return result;
	}

	void Skip(const vector<idx_t> &batch, const string &why, Went went = Went::NOWHERE, bool try_next = false) {
		if (went == Went::NOWHERE) {
			NoteUnsent(ItemsOf(batch), why);
		}
		for (auto i : batch) {
			answers[i].error = "skipped: " + why; // each thread writes only its own rows
			answers[i].try_next = try_next;
		}
		if (!try_next) {
			AddSkipped(batch.size());
		}
	}

	void AddSkipped(idx_t n) {
		if (!pass.check) {
			qs.AddSkipped(n);
		}
	}

	//! One log line per reason, however many rows it held back.
	void NoteUnsent(const vector<Item> &held, const string &why) {
		auto fatal_reason = FatalForLog();
		auto &reason = why == "the query failed" && !fatal_reason.empty() ? fatal_reason : why;
		bool stopped = !fatal_reason.empty() || qs.StopReason() == why;
		LogUnsent(qs, route, held, why == CANCELLED ? "cancelled" : stopped ? "stopped" : "skipped", reason);
	}

	void Record(bool ok) {
		auto change = db.Record(profile.name, ok, settings.fail_after, qs.query_id);
		if (change.empty()) {
			return;
		}
		LogEntry entry;
		entry.query_id = qs.query_id;
		entry.tag = settings.tag;
		entry.profile = profile.name;
		entry.model = profile.model;
		entry.outcome = change;
		db.Log(std::move(entry), idx_t(settings.log_rows));
	}

	LogEntry EntryFor(const vector<Item> &batch_items, const Sent &sent, double estimate) {
		auto entry = EntryAbout(qs, route, batch_items);
		entry.first_status = sent.first_status;
		entry.http_status = sent.status;
		entry.attempts = sent.attempts;
		entry.wait_seconds = sent.wait_seconds;
		entry.seconds = sent.seconds;
		entry.last_try_seconds = sent.last_try_seconds;
		entry.request_id = sent.request_id;
		entry.usd = double(sent.unbilled_tries) * estimate;
		entry.usd_is_estimate = sent.unbilled_tries > 0;
		return entry;
	}

	//! The one place a running query is stopped, so the log always has a line for it, even with no rows left.
	void Stop(const string &reason) {
		qs.Stop(reason);
		LogUnsent(qs, route, {}, "stopped", reason);
	}

	void StopAndSkip(const vector<idx_t> &batch, const string &reason) {
		Stop(reason);
		Skip(batch, reason);
	}

	//! `for_log`: the same without words from the row, when `error` has some.
	void SetFatal(const vector<idx_t> &batch, const string &text, const string &for_log = "") {
		auto error = Scrub(text, profile);
		for (auto i : batch) {
			qs.RememberFailure(keys[i], error);
		}
		lock_guard<mutex> guard(fatal_lock);
		if (fatal.empty()) {
			fatal = error;
			fatal_for_log = for_log.empty() ? error : for_log;
			LogUnsent(qs, route, {}, "stopped", fatal_for_log);
		}
	}

	string FatalForLog() {
		lock_guard<mutex> guard(fatal_lock);
		return fatal_for_log;
	}

	ClientContext &context;
	QueryState &qs;
	const Route &route;
	DatabaseState &db;
	OnStop mode;
	const vector<Item> &items;
	const vector<CacheKey> &keys;
	const Pass pass;
	vector<Answer> &answers;
	const Profile &profile;
	const Settings &settings;
	mutex fatal_lock;
	string fatal;
	string fatal_for_log;
};

//! Questions about the same row, as groups: the row then goes out once. Asking the same question of equal rows stays
//! apart, so typed_batch_size still counts rows.
vector<vector<idx_t>> GroupByRow(const vector<Item> &items, const vector<idx_t> &todo, idx_t most_questions) {
	vector<vector<idx_t>> groups;
	unordered_map<hash_t, idx_t> latest; // the newest group for an input
	for (auto i : todo) {
		auto &item = items[i];
		if (most_questions > 1 && item.question->photos.empty()) {
			auto hash = Hash(item.Input().c_str(), item.Input().size());
			auto found = latest.find(hash);
			if (found != latest.end()) {
				auto &group = groups[found->second];
				bool joins = group.size() < most_questions && items[group[0]].SameInput(item);
				for (idx_t j = 0; j < group.size() && joins; j++) {
					joins = items[group[j]].question->Key() != item.question->Key();
				}
				if (joins) {
					group.push_back(i);
					continue;
				}
			}
			latest[hash] = groups.size();
		}
		groups.push_back({i});
	}
	return groups;
}

//! Rows that share one request: up to `most_rows` rows and `most_questions` questions. A row with photos goes without
//! other rows: sharing saved only 7% on photos in tests, and Jev fails a whole request over one bad photo.
vector<vector<idx_t>> MakeBatches(const vector<Item> &items, const vector<idx_t> &todo, idx_t most_rows,
                                  idx_t most_questions) {
	vector<vector<idx_t>> batches;
	vector<idx_t> texts;
	idx_t rows = 0;
	auto close = [&]() {
		if (!texts.empty()) {
			batches.push_back(std::move(texts));
		}
		texts.clear();
		rows = 0;
	};
	for (auto &group : GroupByRow(items, todo, most_questions)) {
		if (items[group[0]].HasPhotos()) {
			batches.push_back(std::move(group));
			continue;
		}
		if (texts.size() + group.size() > most_questions) {
			close();
		}
		texts.insert(texts.end(), group.begin(), group.end());
		if (++rows == most_rows) {
			close();
		}
	}
	close();
	return batches;
}

} // namespace

vector<Answer> Run(ClientContext &context, QueryState &qs, const Route &route, OnStop mode, const vector<Item> &items,
                   const vector<CacheKey> &keys, Pass pass) {
	auto &db = DatabaseState::Get(context);
	auto &s = qs.settings;
	vector<Answer> answers(items.size());

	// Photos Jev would refuse, and too-long inputs, are refused here, never cut or resized in secret.
	vector<idx_t> todo;
	vector<Item> refused; // questions about one row, refused for one reason: they share a log line
	string refused_rule;
	auto log_refused = [&]() {
		if (!refused.empty()) {
			LogUnsent(qs, route, refused, "skipped", refused_rule);
			refused.clear();
		}
	};
	for (idx_t i = 0; i < items.size(); i++) {
		auto &item = items[i];
		string why, fix;
		string rule = "photo the service cannot take"; // the log's reason: the same for every row it holds back
		if (item.HasPhotos()) {
			why = route.provider->PhotosProblem(item.photos, item.question->photos);
		}
		// A check wraps an input that already passed, so it may be a little longer.
		if (why.empty() && !pass.counted && int64_t(item.Input().size()) > s.max_input_chars) {
			why = StringUtil::Format("input of %d bytes is over typed_max_input_chars (%d)", item.Input().size(),
			                         s.max_input_chars);
			rule = StringUtil::Format("input over typed_max_input_chars (%d)", s.max_input_chars);
			fix = ". Shorten it, e.g. left(body, 4000), or raise the setting";
		}
		if (why.empty()) {
			todo.push_back(i);
			continue;
		}
		if (!refused.empty() && (refused[0].shared_input != item.shared_input || refused_rule != rule)) {
			log_refused();
		}
		refused.push_back(item);
		refused_rule = rule;
		if (mode == OnStop::ERROR) {
			log_refused();
			throw InvalidInputException("typed_ai: %s%s", why, fix);
		}
		answers[i].error = "skipped: " + why;
		qs.AddSkipped(pass.check ? 0 : 1);
	}
	log_refused();

	auto broken = todo.empty() ? "" : qs.WhyBroken(route.profile.name);
	if (!broken.empty()) {
		throw InvalidInputException(broken);
	}
	auto stopped = qs.StopReason(pass.check);
	if (!stopped.empty()) {
		// DuckDB drops errors raised while it folds fixed values at planning and runs the call again, so a stopped job
		// must fail here too or that second run would quietly return NULL.
		if (mode == OnStop::ERROR) {
			throw InvalidInputException(StopMessage(context, qs, stopped));
		}
		vector<Item> held;
		for (auto i : todo) {
			answers[i].error = "skipped: " + stopped;
			held.push_back(items[i]);
		}
		LogUnsent(qs, route, held, "stopped", stopped);
		qs.AddSkipped(pass.check ? 0 : todo.size());
		return answers;
	}

	auto items_from = [&](idx_t start) {
		vector<Item> rest;
		for (idx_t k = start; k < todo.size(); k++) {
			rest.push_back(items[todo[k]]);
		}
		return rest;
	};
	// Row cap: in 'error' mode the whole block is refused before anything is sent.
	if (!pass.counted && mode == OnStop::ERROR && qs.Current().rows_granted + todo.size() > idx_t(s.max_rows)) {
		LogUnsent(qs, route, items_from(0), "stopped",
		          StringUtil::Format("row cap of %d rows per query reached (typed_max_rows)", s.max_rows));
		throw InvalidInputException(RowCapMessage(s.max_rows));
	}
	// The rows the cap still allows are sent first; the job is marked stopped after them (end of Run).
	auto granted = pass.counted ? todo.size() : qs.TakeRows(todo.size());
	string cap_reason;
	if (granted < todo.size()) {
		cap_reason = StringUtil::Format("row cap of %d rows per query reached (typed_max_rows)", s.max_rows);
		LogUnsent(qs, route, items_from(granted), "stopped", cap_reason);
		for (idx_t k = granted; k < todo.size(); k++) {
			answers[todo[k]].error = "skipped: " + cap_reason;
		}
		qs.AddSkipped(todo.size() - granted);
		todo.resize(granted);
	}

	auto most = route.provider->Caps().max_rows_per_request;
	auto batches = MakeBatches(items, todo, idx_t(MinValue<int64_t>(s.batch_size, int64_t(most))), most);

	if (!cap_reason.empty() && s.dry_run) {
		qs.Stop(cap_reason, true);
	}
	if (s.dry_run) {
		for (auto &batch : batches) {
			vector<Item> batch_items;
			for (auto i : batch) {
				batch_items.push_back(items[i]);
				answers[i].error = DRY_RUN;
			}
			db.AddDryRun(EstimateUsd(route, batch_items, db.EstimateScale(route.profile.name)));
		}
		return answers;
	}
	if (batches.empty()) {
		if (!cap_reason.empty()) {
			qs.Stop(cap_reason, true);
		}
		return answers;
	}
	if (!context.db->ExtensionIsLoaded("httpfs")) {
		try {
			ExtensionHelper::AutoLoadExtension(context, "httpfs");
		} catch (std::exception &e) {
			throw InvalidInputException(
			    "typed_ai: DuckDB's httpfs extension is missing, and typed_ai needs it to reach "
			    "the AI service. Run: INSTALL httpfs; LOAD httpfs; (DuckDB said: %s)",
			    ErrorData(e).RawMessage());
		}
	}

	BatchSender sender(context, qs, route, mode, items, keys, pass, answers);
	std::atomic<idx_t> next {0};
	auto work = [&]() {
		for (idx_t b = next++; b < batches.size(); b = next++) {
			sender.Send(batches[b]);
		}
	};
	// A profile's first request goes alone, so its real bill calibrates the estimate before requests run in parallel.
	if (!db.HasScale(route.profile.name)) {
		sender.Send(batches[next++]);
	}
	auto workers = MinValue<idx_t>(idx_t(s.concurrency), batches.size());
	vector<std::thread> threads;
	for (idx_t t = 1; t < workers; t++) {
		threads.emplace_back(work);
	}
	work(); // this thread works too
	for (auto &thread : threads) {
		thread.join();
	}

	if (!cap_reason.empty()) {
		qs.Stop(cap_reason, true);
	}
	auto fatal = sender.Fatal();
	if (!fatal.empty()) {
		// TRY() runs the block again row by row; the rows without an answer must not count against the cap twice.
		idx_t unanswered = 0;
		for (auto i : todo) {
			unanswered += answers[i].error.empty() ? 0 : 1;
		}
		qs.GiveBackRows(pass.counted ? 0 : unanswered);
		throw InvalidInputException(fatal);
	}
	if (context.IsInterrupted()) {
		throw InterruptException();
	}
	auto reason = qs.StopReason();
	if (mode == OnStop::ERROR && !reason.empty()) {
		throw InvalidInputException(StopMessage(context, qs, reason));
	}
	return answers;
}

} // namespace typed_ai
} // namespace duckdb
