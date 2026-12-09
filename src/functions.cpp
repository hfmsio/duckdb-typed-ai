#include "typed_ai/compat.hpp"
#include "typed_ai/functions.hpp"
#include "typed_ai/json.hpp"
#include "typed_ai/profile.hpp"
#include "typed_ai/runner.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {
namespace typed_ai {

namespace {

enum class Shape : uint8_t { IS, PROB, PICK, SCORE, ASK, BOX };

struct TypedBindData : public FunctionData {
	TypedBindData(Shape shape, OnStop mode) : shape(shape), mode(mode) {
	}
	Shape shape;
	//! Fixed when the query is planned, because it decides the return type.
	OnStop mode;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<TypedBindData>(shape, mode);
	}
	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<TypedBindData>();
		return shape == o.shape && mode == o.mode;
	}
};

Kind KindOf(Shape shape) {
	return shape == Shape::PICK    ? Kind::PICK
	       : shape == Shape::SCORE ? Kind::SCORE
	       : shape == Shape::BOX   ? Kind::BOX
	                               : Kind::YES_NO;
}

//! Options from a list of names, or from a MAP of name to picture (NULL for an option with no picture).
void ReadOptions(const Value &options, Question &q) {
	if (options.type().id() != LogicalTypeId::MAP) {
		for (auto &option : ListValue::GetChildren(options)) {
			if (option.IsNull()) {
				throw InvalidInputException("typed_ai: the options list contains NULL");
			}
			q.options.push_back(option.ToString());
		}
		return;
	}
	JsonWriter w;
	auto criteria = yyjson_mut_obj(w.doc);
	for (auto &entry : ListValue::GetChildren(options)) {
		auto &pair = StructValue::GetChildren(entry);
		if (pair[0].IsNull()) {
			throw InvalidInputException("typed_ai: the options map has a NULL name");
		}
		auto name = pair[0].ToString();
		q.options.push_back(name);
		Photo photo;
		if (pair[1].IsNull()) {
			yyjson_mut_obj_add(criteria, w.Str(name), yyjson_mut_null(w.doc));
			continue;
		}
		if (!Photo::Of(pair[1], photo)) {
			throw InvalidInputException("typed_ai: the picture for option '%s': it is not a photo", name);
		}
		AddPhoto(q.photos, photo);
		yyjson_mut_obj_add(criteria, w.Str(name), w.Str(photo.ref));
	}
	q.criteria_json = w.Write(criteria);
}

//! "<provider> cannot do this; these can", worked out from what each provider declares.
string Cannot(const string &what, bool Capabilities::*feature, const Profile &profile) {
	vector<string> able;
	for (auto &name : Provider::Names()) {
		if (Provider::Create(name)->Caps().*feature) {
			able.push_back(name);
		}
	}
	return StringUtil::Format("provider '%s' (profile '%s') cannot %s. Providers that can: %s. SET typed_profile to "
	                          "a profile that uses one",
	                          profile.provider, profile.name, what, StringUtil::Join(able, ", "));
}

//! A question this provider can never answer stops the query in every mode, before any call: skipping would
//! return nothing but NULLs. Option pictures are the same for every row, so a bad one stops it too.
void CheckProvider(const Question &q, const Provider &provider, const Profile &profile) {
	auto caps = provider.Caps();
	if (q.kind == Kind::BOX && !caps.box) {
		throw InvalidInputException("typed_ai: %s", Cannot("run typed_box", &Capabilities::box, profile));
	}
	if (q.photos.empty()) {
		return;
	}
	if (!caps.picture_options) {
		throw InvalidInputException("typed_ai: %s",
		                            Cannot("use pictures as options", &Capabilities::picture_options, profile));
	}
	JsonDoc criteria(q.criteria_json);
	for (auto &option : q.options) {
		auto ref = GetString(criteria.Root(), option.c_str());
		for (auto &photo : q.photos) {
			auto why = photo.ref == ref ? provider.PhotoProblem(photo) : "";
			if (!why.empty()) {
				throw InvalidInputException("typed_ai: the picture for option '%s': %s", option, why);
			}
		}
	}
}

//! Why this one row cannot go to this provider, or empty.
string Unsupported(const Question &q, const vector<Photo> &photos, const Capabilities &caps, const Profile &profile) {
	if (q.kind == Kind::BOX && photos.empty()) {
		return "typed_box needs a photo (a PNG or JPEG BLOB) as its first argument, e.g. content from read_blob";
	}
	return photos.empty() || caps.photo_input ? "" : Cannot("read photos", &Capabilities::photo_input, profile);
}

//! typed_ask's question: {"v": 1, "type": "yes_no"|"pick"|"score", "question": "..", "options"|"levels": [..],
//! "criteria": {..}}
Question ParseAsk(const string &json) {
	JsonDoc parsed(json);
	auto root = parsed.doc ? parsed.Root() : nullptr;
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("typed_ai: typed_ask needs a JSON object, e.g. {\"v\": 1, \"type\": \"yes_no\", "
		                            "\"question\": \"...\"}; got: %s",
		                            json.substr(0, 200));
	}
	if (GetNumber(Field(root, "v"), 1) != 1) {
		throw InvalidInputException("typed_ai: typed_ask question version must be 1");
	}
	Question q;
	auto type = GetString(root, "type");
	if (type == "yes_no") {
		q.kind = Kind::YES_NO;
	} else if (type == "pick") {
		q.kind = Kind::PICK;
	} else if (type == "score") {
		q.kind = Kind::SCORE;
	} else {
		throw InvalidInputException(
		    "typed_ai: typed_ask \"type\" must be \"yes_no\", \"pick\" or \"score\"; got \"%s\"", type);
	}
	q.text = GetString(root, "question");
	auto list = Field(root, q.kind == Kind::SCORE ? "levels" : "options");
	size_t idx, max;
	yyjson_val *option;
	yyjson_arr_foreach(list, idx, max, option) {
		q.options.push_back(yyjson_is_str(option) ? yyjson_get_str(option) : "");
	}
	auto criteria = Field(root, "criteria");
	if (criteria) {
		size_t len;
		auto text = yyjson_val_write(criteria, 0, &len);
		q.criteria_json = string(text, len);
		free(text);
	}
	return q;
}

Question QuestionAt(const TypedBindData &bind, DataChunk &args, idx_t row) {
	if (bind.shape == Shape::ASK) {
		return ParseAsk(args.GetValue(1, row).ToString());
	}
	Question q;
	q.kind = KindOf(bind.shape);
	q.text = args.GetValue(1, row).ToString();
	if (q.kind == Kind::PICK || q.kind == Kind::SCORE) {
		ReadOptions(args.GetValue(2, row), q);
	}
	return q;
}

//! True when two rows ask the same question with the same options. Values are compared, not hashed: cheap next to
//! reading them.
bool SameQuestion(DataChunk &args, idx_t a, idx_t b) {
	for (idx_t col = 1; col < args.ColumnCount(); col++) {
		if (!Value::NotDistinctFrom(args.GetValue(col, a), args.GetValue(col, b))) {
			return false;
		}
	}
	return true;
}

LogicalType BoxType() {
	return LogicalType::STRUCT({{"left", LogicalType::DOUBLE},
	                            {"top", LogicalType::DOUBLE},
	                            {"right", LogicalType::DOUBLE},
	                            {"bottom", LogicalType::DOUBLE},
	                            {"confidence", LogicalType::DOUBLE}});
}

Value ResultValue(const TypedBindData &bind, const LogicalType &type, const Answer &a, double threshold) {
	bool answered = a.error.empty();
	Value value;
	switch (bind.shape) {
	case Shape::IS:
		return answered ? Value::BOOLEAN(a.value >= threshold) : Value(type);
	case Shape::PICK:
		value = answered ? Value(a.choice) : Value(LogicalType::VARCHAR);
		break;
	case Shape::BOX:
		value = answered
		            ? Value::STRUCT(
		                  {{"left", Value::DOUBLE(a.left)},
		                   {"top", Value::DOUBLE(a.top)},
		                   {"right", Value::DOUBLE(a.right)},
		                   {"bottom", Value::DOUBLE(a.bottom)},
		                   {"confidence", a.confidence < 0 ? Value(LogicalType::DOUBLE) : Value::DOUBLE(a.confidence)}})
		            : Value(BoxType());
		break;
	default:
		value = answered ? Value::DOUBLE(a.value) : Value(LogicalType::DOUBLE);
		break;
	}
	if (bind.mode != OnStop::ROW) {
		return value;
	}
	child_list_t<Value> pair {{"value", value}, {"error", answered ? Value(LogicalType::VARCHAR) : Value(a.error)}};
	return Value::STRUCT(std::move(pair));
}

void Execute(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind = BindData(state).Cast<TypedBindData>();
	auto &context = state.GetContext();
	auto rows = args.size();
	vector<bool> is_null(rows, false);
	bool any_value = false;
	for (idx_t row = 0; row < rows; row++) {
		for (idx_t col = 0; col < args.ColumnCount(); col++) {
			is_null[row] = is_null[row] || args.GetValue(col, row).IsNull();
		}
		any_value = any_value || !is_null[row];
	}
	if (!any_value) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::SetNull(result, true); // NULL in, NULL out: no profile or key needed
		return;
	}

	auto &qs = QueryState::Get(context);
	qs.Prepare(context);
	auto &db = DatabaseState::Get(context);
	auto caps = qs.provider->Caps();
	vector<Question> questions(rows);
	vector<Answer> answers(rows);
	vector<idx_t> misses;
	vector<Item> items;
	vector<CacheKey> keys;

	idx_t previous = rows; // the last row whose question was read
	for (idx_t row = 0; row < rows; row++) {
		if (is_null[row]) {
			continue; // NULL in, NULL out, no call
		}
		// Rows usually share one question; reuse it, so option pictures are read and held once.
		if (previous < rows && SameQuestion(args, previous, row)) {
			questions[row] = questions[previous];
		} else {
			questions[row] = QuestionAt(bind, args, row);
			CheckQuestion(questions[row], caps, qs.profile.provider);
			CheckProvider(questions[row], *qs.provider, qs.profile);
		}
		previous = row;
		vector<Photo> photos;
		auto input = InputText(args.GetValue(0, row), photos);
		auto why = Unsupported(questions[row], photos, caps, qs.profile);
		if (!why.empty()) {
			if (bind.mode == OnStop::ERROR) {
				throw InvalidInputException("typed_ai: %s", why);
			}
			answers[row].error = "skipped: " + why;
			qs.AddSkipped(1);
			continue;
		}
		// A photo appears in the input by a hash of its bytes, so the key tells photos apart.
		auto key = CacheKey::Of(qs.profile, questions[row], input);
		if (db.Lookup(key, answers[row])) {
			continue;
		}
		misses.push_back(row);
		items.emplace_back(std::move(input), &questions[row]);
		items.back().photos = std::move(photos);
		keys.push_back(key);
	}

	auto fresh = Run(context, qs, bind.mode, items, keys);
	for (idx_t k = 0; k < misses.size(); k++) {
		answers[misses[k]] = std::move(fresh[k]);
	}

	auto &type = result.GetType();
	for (idx_t row = 0; row < rows; row++) {
		if (is_null[row]) {
			result.SetValue(row, Value(type));
		} else if (bind.shape == Shape::ASK) {
			MutableData<string_t>(result)[row] = StringVector::AddString(result, answers[row].ToJson(questions[row]));
		} else {
			double threshold =
			    args.ColumnCount() > 2 && bind.shape == Shape::IS ? args.GetValue(2, row).GetValue<double>() : 0.5;
			if (threshold < 0 || threshold > 1) {
				throw InvalidInputException("typed_ai: the threshold must be between 0 and 1; it is %f", threshold);
			}
			result.SetValue(row, ResultValue(bind, type, answers[row], threshold));
		}
	}
}

LogicalType ReturnType(Shape shape, OnStop mode) {
	if (shape == Shape::IS) {
		return LogicalType::BOOLEAN;
	}
	if (shape == Shape::ASK) {
		return LogicalType::JSON();
	}
	auto value = shape == Shape::PICK ? LogicalType::VARCHAR : shape == Shape::BOX ? BoxType() : LogicalType::DOUBLE;
	if (mode != OnStop::ROW) {
		return value;
	}
	return LogicalType::STRUCT({{"value", value}, {"error", LogicalType::VARCHAR}});
}

//! Checks constant arguments while the query is planned, before any call.
void CheckConstants(ClientContext &context, Shape shape, vector<unique_ptr<Expression>> &arguments) {
	auto constant = [&](idx_t i) {
		return arguments.size() > i && arguments[i]->IsFoldable()
		           ? ExpressionExecutor::EvaluateScalar(context, *arguments[i])
		           : Value();
	};
	if (shape == Shape::ASK) {
		auto json = constant(1);
		if (!json.IsNull()) {
			ParseAsk(json.ToString());
		}
		return;
	}
	if (shape == Shape::PICK || shape == Shape::SCORE) {
		auto options = constant(2);
		if (!options.IsNull()) {
			Question q;
			q.kind = KindOf(shape);
			q.text = "?";
			ReadOptions(options, q);
			CheckQuestion(q, {1, 255, 10, false, 0, false, false, false, "none"}, "");
		}
	}
	if (shape == Shape::IS) {
		auto threshold = constant(2);
		if (!threshold.IsNull() && (threshold.GetValue<double>() < 0 || threshold.GetValue<double>() > 1)) {
			throw InvalidInputException("typed_ai: the threshold must be between 0 and 1");
		}
	}
}

template <Shape SHAPE, class FUNCTION>
unique_ptr<FunctionData> BindShape(ClientContext &context, FUNCTION &function,
                                   vector<unique_ptr<Expression>> &arguments) {
	Arguments(function)[0] = ExprType(*arguments[0]); // any input type; rows arrive as structs
	auto mode = Settings::ReadOnStop(context);
	function.SetReturnType(ReturnType(SHAPE, mode));
	CheckConstants(context, SHAPE, arguments);
	return make_uniq<TypedBindData>(SHAPE, mode);
}

#ifdef TYPED_AI_DUCKDB_V2
template <Shape SHAPE>
unique_ptr<FunctionData> Bind(BindScalarFunctionInput &input) {
	return BindShape<SHAPE>(input.GetClientContext(), input.GetBoundFunction(), input.GetArguments());
}
#else
template <Shape SHAPE>
unique_ptr<FunctionData> Bind(ClientContext &context, ScalarFunction &function,
                              vector<unique_ptr<Expression>> &arguments) {
	return BindShape<SHAPE>(context, function, arguments);
}
#endif

template <Shape SHAPE>
ScalarFunction Make(const string &name, vector<LogicalType> arguments) {
	// CONSISTENT (the default) and never VOLATILE: VOLATILE made ORDER BY .. LIMIT 10 judge every row.
	ScalarFunction function(Id(name), std::move(arguments), LogicalType::ANY, Execute, Bind<SHAPE>);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetFallible(); // it raises errors on purpose (limits, bad keys); DuckDB 2.0 requires saying so
	return function;
}

// ---- typed_providers() ----

struct ProvidersState : public GlobalTableFunctionState {
	idx_t next = 0;
};

unique_ptr<FunctionData> ProvidersBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                       NameList &names) {
	auto add = [&](const string &name, const LogicalType &type) {
		names.push_back(Id(name));
		types.push_back(type);
	};
	add("provider", LogicalType::VARCHAR);
	add("default_model", LogicalType::VARCHAR);
	add("photos", LogicalType::BOOLEAN);
	add("picture_options", LogicalType::BOOLEAN);
	add("box", LogicalType::BOOLEAN);
	add("rows_per_request", LogicalType::BIGINT);
	add("max_options", LogicalType::BIGINT);
	add("max_levels", LogicalType::BIGINT);
	add("vendor_says_calibrated", LogicalType::BOOLEAN);
	add("confidence_means", LogicalType::VARCHAR);
	add("usd_per_mtok_in", LogicalType::DOUBLE);
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> ProvidersInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ProvidersState>();
}

//! Read from what each provider declares, the same facts the checks use.
void ProvidersScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ProvidersState>();
	auto &names = Provider::Names();
	idx_t count = 0;
	for (; state.next < names.size() && count < STANDARD_VECTOR_SIZE; state.next++, count++) {
		auto provider = Provider::Create(names[state.next]);
		auto caps = provider->Caps();
		auto model = provider->DefaultModel();
		auto price = provider->DefaultPrice();
		vector<Value> row {Value(names[state.next]),
		                   model.empty() ? Value(LogicalType::VARCHAR) : Value(model),
		                   Value::BOOLEAN(caps.photo_input),
		                   Value::BOOLEAN(caps.picture_options),
		                   Value::BOOLEAN(caps.box),
		                   Value::BIGINT(int64_t(caps.max_rows_per_request)),
		                   Value::BIGINT(int64_t(caps.max_options)),
		                   Value::BIGINT(int64_t(caps.max_levels)),
		                   Value::BOOLEAN(caps.calibrated),
		                   Value(caps.confidence_means),
		                   price.Known() ? Value::DOUBLE(price.in) : Value(LogicalType::DOUBLE)};
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
	}
	output.SetCardinality(count);
}

// ---- typed_usage() ----

struct UsageState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> UsageBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                   NameList &names) {
	auto add = [&](const string &name, const LogicalType &type) {
		names.push_back(Id(name));
		types.push_back(type);
	};
	add("profile", LogicalType::VARCHAR);
	add("provider", LogicalType::VARCHAR);
	add("model", LogicalType::VARCHAR);
	add("spent_usd", LogicalType::DOUBLE);
	add("budget_usd", LogicalType::DOUBLE);
	add("dry_run_usd", LogicalType::DOUBLE);
	add("requests", LogicalType::BIGINT);
	add("retries", LogicalType::BIGINT);
	add("failures", LogicalType::BIGINT);
	add("input_tokens", LogicalType::BIGINT);
	add("output_tokens", LogicalType::BIGINT);
	add("cache_hits", LogicalType::BIGINT);
	add("cache_entries", LogicalType::BIGINT);
	add("breaker", LogicalType::VARCHAR);
	add("last_query_rows_sent", LogicalType::BIGINT);
	add("last_query_answered", LogicalType::BIGINT);
	add("last_query_skipped", LogicalType::BIGINT);
	add("last_query_stop_reason", LogicalType::VARCHAR);
	add("last_error", LogicalType::VARCHAR);
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> UsageInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<UsageState>();
}

void UsageScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<UsageState>();
	if (state.done) {
		return;
	}
	state.done = true;
	auto &db = DatabaseState::Get(context);
	auto counters = db.Snapshot();
	auto settings = Settings::Read(context);
	auto last = QueryState::Get(context).Last();

	Profile profile;
	unique_ptr<Provider> provider;
	try {
		profile = ResolveProfile(context, settings.profile_name, provider);
	} catch (std::exception &) {
		// typed_usage() still reports spend when no profile is usable yet.
	}
	auto text = [](const string &s) {
		return s.empty() ? Value() : Value(s);
	};
	vector<Value> row {text(profile.name),
	                   text(profile.provider),
	                   text(profile.model),
	                   Value::DOUBLE(counters.spent_usd),
	                   Value::DOUBLE(settings.budget_usd),
	                   Value::DOUBLE(counters.dry_run_usd),
	                   Value::BIGINT(int64_t(counters.requests)),
	                   Value::BIGINT(int64_t(counters.retries)),
	                   Value::BIGINT(int64_t(counters.failures)),
	                   Value::BIGINT(int64_t(counters.input_tokens)),
	                   Value::BIGINT(int64_t(counters.output_tokens)),
	                   Value::BIGINT(int64_t(counters.cache_hits)),
	                   Value::BIGINT(int64_t(db.CacheEntries())),
	                   Value(profile.name.empty()           ? "unknown"
	                         : db.BreakerOpen(profile.name) ? "open"
	                                                        : "closed"),
	                   Value::BIGINT(int64_t(last.rows_sent)),
	                   Value::BIGINT(int64_t(last.rows_answered)),
	                   Value::BIGINT(int64_t(last.rows_skipped)),
	                   text(last.stop_reason),
	                   text(counters.last_error)};
	for (idx_t col = 0; col < row.size(); col++) {
		output.SetValue(col, 0, row[col]);
	}
	output.SetCardinality(1);
}

} // namespace

//! Adds the one-line help that duckdb_functions() and the extension's store page show.
template <class INFO, class FUNCTION>
INFO Described(FUNCTION function, const string &description, const string &example) {
	INFO info(std::move(function));
	FunctionDescription help;
	help.description = description;
	help.examples = {example};
	info.descriptions.push_back(help);
	return info;
}

void RegisterFunctions(ExtensionLoader &loader) {
	using Scalar = CreateScalarFunctionInfo;
	auto list = LogicalType::LIST(LogicalType::VARCHAR);
	ScalarFunctionSet is_set("typed_is");
	is_set.AddFunction(Make<Shape::IS>("typed_is", {LogicalType::ANY, LogicalType::VARCHAR}));
	is_set.AddFunction(Make<Shape::IS>("typed_is", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::DOUBLE}));
	loader.RegisterFunction(Described<Scalar>(is_set,
	                                          "True when the AI thinks the statement is true (cutoff 0.5 unless given)",
	                                          "typed_is(review, 'the customer is angry')"));
	loader.RegisterFunction(Described<Scalar>(Make<Shape::PROB>("typed_prob", {LogicalType::ANY, LogicalType::VARCHAR}),
	                                          "How likely the statement is true, from 0 to 1",
	                                          "typed_prob(item, 'the owner needs this back today')"));
	ScalarFunctionSet pick_set("typed_pick");
	pick_set.AddFunction(Make<Shape::PICK>("typed_pick", {LogicalType::ANY, LogicalType::VARCHAR, list}));
	pick_set.AddFunction(Make<Shape::PICK>("typed_pick", {LogicalType::ANY, LogicalType::VARCHAR,
	                                                      LogicalType::MAP(LogicalType::VARCHAR, LogicalType::BLOB)}));
	loader.RegisterFunction(Described<Scalar>(
	    pick_set, "The option that fits best; options are names, or a MAP of name to picture (see typed_providers)",
	    "typed_pick(item, 'which shelf?', ['food', 'tools', 'other'])"));
	loader.RegisterFunction(
	    Described<Scalar>(Make<Shape::SCORE>("typed_score", {LogicalType::ANY, LogicalType::VARCHAR, list}),
	                      "A rating: 0 for the first level, 1 for the next, and so on",
	                      "typed_score(answer, 'how helpful is it?', ['not', 'a bit', 'very'])"));
	loader.RegisterFunction(Described<Scalar>(Make<Shape::ASK>("typed_ask", {LogicalType::ANY, LogicalType::VARCHAR}),
	                                          "The full answer as JSON, with the odds for every option",
	                                          "typed_ask(note, '{\"v\": 1, \"type\": \"pick\", \"question\": \"how "
	                                          "urgent?\", \"options\": [\"now\", \"later\"]}')"));
	loader.RegisterFunction(
	    Described<Scalar>(Make<Shape::BOX>("typed_box", {LogicalType::ANY, LogicalType::VARCHAR}),
	                      "Where something is in a photo: box edges from 0 to 1, and confidence (Jev only)",
	                      "typed_box(content, 'the coffee mug')"));
	loader.RegisterFunction(Described<CreateTableFunctionInfo>(
	    TableFunction(Id("typed_usage"), {}, UsageScan, UsageBind, UsageInit),
	    "What has been spent, the limit, and how many answers were reused", "FROM typed_usage()"));
	loader.RegisterFunction(Described<CreateTableFunctionInfo>(
	    TableFunction(Id("typed_providers"), {}, ProvidersScan, ProvidersBind, ProvidersInit),
	    "What each AI provider can do, its limits and price", "FROM typed_providers()"));
}

} // namespace typed_ai
} // namespace duckdb
