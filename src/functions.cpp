#include "typed_ai/compat.hpp"
#include "typed_ai/fields.hpp"
#include "typed_ai/functions.hpp"
#include "typed_ai/json.hpp"
#include "typed_ai/profile.hpp"
#include "typed_ai/runner.hpp"

#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <algorithm>

namespace duckdb {
namespace typed_ai {

namespace {

enum class Shape : uint8_t { IS, PROB, PICK, SCORE, ASK, BOX, TEXT, FILL, FILL_SURE, FILL_AGREED, PICK_SURE };

struct TypedBindData : public FunctionData {
	TypedBindData(Shape shape, OnStop mode) : shape(shape), mode(mode) {
	}
	Shape shape;
	//! Fixed when the query is planned, because it decides the return type.
	OnStop mode;
	//! FILL: the struct each row returns, also fixed when the query is planned.
	LogicalType fields;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<TypedBindData>(shape, mode);
		copy->fields = fields;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		auto &o = other.Cast<TypedBindData>();
		return shape == o.shape && mode == o.mode && fields == o.fields;
	}
};

Kind KindOf(Shape shape) {
	switch (shape) {
	case Shape::PICK:
	case Shape::PICK_SURE:
		return Kind::PICK;
	case Shape::SCORE:
		return Kind::SCORE;
	case Shape::BOX:
		return Kind::BOX;
	case Shape::TEXT:
		return Kind::TEXT;
	case Shape::FILL:
	case Shape::FILL_SURE:
	case Shape::FILL_AGREED:
		return Kind::FILL;
	default:
		return Kind::YES_NO;
	}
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
string Cannot(const string &what, bool Capabilities::*feature, const Profile &profile,
              const string &setting = "typed_profile") {
	vector<string> able;
	for (auto &name : Provider::Names()) {
		if (Provider::Create(name)->Caps().*feature) {
			able.push_back(name);
		}
	}
	return StringUtil::Format("provider '%s' (profile '%s') cannot %s. Providers that can: %s. SET %s to a "
	                          "profile that uses one",
	                          profile.provider, profile.name, what, StringUtil::Join(able, ", "), setting);
}

//! A question this provider can never answer stops the query in every mode, before any call: skipping would
//! return nothing but NULLs. Option pictures are the same for every row, so a bad one stops it too.
void CheckProvider(const Question &q, const Provider &provider, const Profile &profile,
                   const string &writer_setting = "typed_text_profile") {
	auto caps = provider.Caps();
	if (q.Writes() && !caps.writes) {
		throw InvalidInputException("typed_ai: %s",
		                            Cannot("write text", &Capabilities::writes, profile, writer_setting));
	}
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
	return photos.empty() || caps.photo_input || q.Writes()
	           ? ""
	           : Cannot("read photos", &Capabilities::photo_input, profile);
}

//! What one row is asked. Only typed_ask can ask several questions, each with a name.
struct Asked {
	vector<Question> questions;
	vector<string> names;
};

//! One typed_ask question: {"type": "yes_no"|"pick"|"score", "question": "..", "options"|"levels": [..],
//! "criteria": {..}}
Question ParseQuestion(yyjson_val *root) {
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

//! typed_ask's argument: {"v": 1, ..one question..} or {"v": 1, "questions": {"name": {..one question..}, ..}}
Asked ParseAsk(const string &json) {
	constexpr idx_t MOST_QUESTIONS = 50;
	JsonDoc parsed(json);
	auto root = parsed.doc ? parsed.Root() : nullptr;
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("typed_ai: typed_ask needs a JSON object, e.g. {\"v\": 1, \"type\": \"yes_no\", "
		                            "\"question\": \"...\"}; got: %s",
		                            Clip(json, 200));
	}
	if (GetNumber(Field(root, "v"), 1) != 1) {
		throw InvalidInputException("typed_ai: typed_ask question version must be 1");
	}
	Asked asked;
	auto several = Field(root, "questions");
	if (!several) {
		asked.questions.push_back(ParseQuestion(root));
		return asked;
	}
	if (!yyjson_is_obj(several) || yyjson_obj_size(several) == 0 || yyjson_obj_size(several) > MOST_QUESTIONS) {
		throw InvalidInputException("typed_ai: typed_ask \"questions\" must be an object with 1 to %d named questions, "
		                            "e.g. {\"urgent\": {\"type\": \"yes_no\", \"question\": \"...\"}}",
		                            MOST_QUESTIONS);
	}
	size_t idx, max;
	yyjson_val *key, *question;
	yyjson_obj_foreach(several, idx, max, key, question) {
		string name(yyjson_get_str(key), yyjson_get_len(key));
		if (std::find(asked.names.begin(), asked.names.end(), name) != asked.names.end()) {
			throw InvalidInputException("typed_ai: typed_ask has two questions named '%s'", name);
		}
		asked.names.push_back(name);
		asked.questions.push_back(ParseQuestion(question));
	}
	return asked;
}

Asked QuestionsAt(const TypedBindData &bind, DataChunk &args, idx_t row, idx_t max_output_tokens) {
	if (bind.shape == Shape::ASK) {
		return ParseAsk(args.GetValue(1, row).ToString());
	}
	Question q;
	q.kind = KindOf(bind.shape);
	q.text = args.GetValue(1, row).ToString();
	if (q.kind == Kind::PICK || q.kind == Kind::SCORE) {
		ReadOptions(args.GetValue(2, row), q);
	}
	q.fields = bind.fields;
	q.max_output_tokens = max_output_tokens;
	Asked asked;
	asked.questions.push_back(std::move(q));
	return asked;
}

//! typed_ask's result: one answer, or an object with the answer to each named question.
string AskResult(const Asked &asked, const vector<Answer> &answers) {
	if (asked.names.empty()) {
		return answers[0].ToJson(asked.questions[0]);
	}
	JsonWriter w;
	auto all = yyjson_mut_obj(w.doc);
	for (idx_t n = 0; n < asked.names.size(); n++) {
		yyjson_mut_obj_add(all, w.Str(asked.names[n]), w.Raw(answers[n].ToJson(asked.questions[n])));
	}
	return w.Write(all);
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

//! typed_pick_sure names each option once in its odds.
void CheckNoRepeats(const vector<string> &options) {
	unordered_set<string> seen;
	for (auto &option : options) {
		if (!seen.insert(option).second) {
			throw InvalidInputException("typed_ai: typed_pick_sure got the option '%s' twice", option);
		}
	}
}

LogicalType BoxType() {
	return LogicalType::STRUCT({{"left", LogicalType::DOUBLE},
	                            {"top", LogicalType::DOUBLE},
	                            {"right", LogicalType::DOUBLE},
	                            {"bottom", LogicalType::DOUBLE},
	                            {"confidence", LogicalType::DOUBLE}});
}

//! typed_pick_sure: the winner, its odds, and the odds of every option in the order given.
Value PickSure(const LogicalType &type, const Question &q, const Answer &a, OnStop mode) {
	bool answered = a.error.empty();
	if (!answered && mode != OnStop::ROW) {
		return Value(type);
	}
	vector<Value> names, odds;
	for (idx_t i = 0; answered && i < q.options.size() && i < a.probabilities.size(); i++) {
		names.emplace_back(q.options[i]);
		odds.push_back(Value::DOUBLE(a.probabilities[i]));
	}
	child_list_t<Value> parts;
	parts.emplace_back("value", answered ? Value(a.choice) : Value(LogicalType::VARCHAR));
	parts.emplace_back("sure", answered ? Value::DOUBLE(a.value) : Value(LogicalType::DOUBLE));
	auto odds_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE);
	parts.emplace_back(
	    "odds", answered ? Value::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE, std::move(names), std::move(odds))
	                     : Value(odds_type));
	if (mode == OnStop::ROW) {
		parts.emplace_back("error", answered ? Value(LogicalType::VARCHAR) : Value(a.error));
	}
	return Value::STRUCT(std::move(parts));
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
	case Shape::TEXT:
		value = answered ? Value(a.choice) : Value(LogicalType::VARCHAR);
		break;
	case Shape::FILL:
		value = answered ? ReadFilled(a.choice, bind.fields) : Value(bind.fields);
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

//! Whether a backup can take this row at all.
bool CanAnswer(const Route &route, const Item &item) {
	auto &q = *item.question;
	auto caps = route.provider->Caps();
	try {
		CheckQuestion(q, caps, route.profile.provider);
		CheckProvider(q, *route.provider, route.profile);
	} catch (std::exception &) {
		return false;
	}
	return Unsupported(q, item.photos, caps, route.profile).empty() &&
	       (!item.HasPhotos() || route.provider->PhotosProblem(item.photos, q.photos).empty());
}

//! Answers every item: from saved answers, then from the first AI, then row by row from the backups.
vector<Answer> AnswerAll(ClientContext &context, QueryState &qs, const Routes &routes, OnStop mode,
                         const vector<Item> &items, bool check) {
	auto &db = DatabaseState::Get(context);
	auto key_of = [&](idx_t route, const Item &item) {
		// A photo appears in the input by a hash of its bytes, so the key tells photos apart.
		return CacheKey::Of(routes[route]->profile, *item.question, item.Input());
	};
	// A row that already ended this query ends it again, with the same words and at no cost.
	auto known_failure = [&](const Item &item) {
		auto key = key_of(0, item);
		auto error = qs.FailureOf(key);
		for (idx_t n = 1; n < routes.size() && error.empty(); n++) {
			error = qs.FailureOf(key.WithBackup(key_of(n, item)));
		}
		return error;
	};
	auto saved = [&](const Item &item, Answer &answer) {
		auto key = key_of(0, item);
		bool found = db.Lookup(key, answer);
		for (idx_t n = 1; n < routes.size() && !found; n++) {
			found = db.Lookup(key.WithBackup(key_of(n, item)), answer);
		}
		return found;
	};

	vector<Answer> answers(items.size());
	vector<idx_t> open;
	idx_t skipped = 0; // refused earlier in this query
	for (idx_t i = 0; i < items.size(); i++) {
		if (saved(items[i], answers[i])) {
			continue;
		}
		auto error = known_failure(items[i]);
		if (!error.empty()) {
			throw InvalidInputException(error);
		}
		if (mode != OnStop::ERROR) {
			answers[i].error = qs.RefusalOf(key_of(0, items[i]));
			if (!answers[i].error.empty()) {
				skipped += check ? 0 : 1;
				continue;
			}
		}
		open.push_back(i);
	}
	if (!check) {
		qs.AddFromCache(items.size() - open.size() - skipped);
		qs.AddSkipped(skipped);
	}
	auto by_backup = [&]() {
		if (!check) {
			qs.AddByBackup(1);
		}
	};
	vector<const string *> failed_by(items.size(), nullptr);
	Pass pass;
	pass.has_backup = routes.size() > 1;
	pass.counted = check;
	pass.check = check;
	for (idx_t n = 0; n < routes.size(); n++) {
		vector<idx_t> rows;
		vector<Item> todo;
		vector<CacheKey> keys;
		for (auto i : open) {
			if (n > 0 && (!answers[i].try_next || !CanAnswer(*routes[n], items[i]))) {
				continue;
			}
			if (n == 0 && check && !CanAnswer(*routes[0], items[i])) {
				// Execute() vets a row against the first AI, but a check only against all judges together.
				auto &first = *routes[0];
				auto why = Unsupported(*items[i].question, items[i].photos, first.provider->Caps(), first.profile);
				answers[i].error =
				    "skipped: " + (why.empty() ? first.provider->PhotosProblem(items[i].photos, {}) : why);
				answers[i].try_next = true;
				continue;
			}
			auto key = key_of(n, items[i]);
			if (n > 0) {
				Answer known;
				if (db.Lookup(key, known)) {
					answers[i] = known;
					by_backup();
					// Saved for this pair too, so a rerun does not ask the first AI again.
					db.Store(key_of(0, items[i]).WithBackup(key), known, qs.query_id,
					         idx_t(qs.settings.cache_mb) << 20);
					continue;
				}
				key = key_of(0, items[i]).WithBackup(key);
			}
			rows.push_back(i);
			todo.push_back(items[i]);
			todo.back().backup_of = failed_by[i];
			failed_by[i] = &routes[n]->profile.name;
			keys.push_back(key);
		}
		auto fresh = Run(context, qs, *routes[n], mode, todo, keys, pass);
		for (idx_t k = 0; k < rows.size(); k++) {
			if (n > 0 && fresh[k].error.empty()) {
				by_backup();
			}
			answers[rows[k]] = std::move(fresh[k]);
		}
		pass.counted = true;
	}

	idx_t unanswered = 0;
	string failure;
	for (auto i : open) {
		if (!answers[i].try_next) {
			continue;
		}
		if (mode == OnStop::ERROR) {
			auto why = answers[i].error;
			why = StringUtil::StartsWith(why, "skipped: ") ? why.substr(9) : why;
			why = "typed_ai: no AI answered a row, backups included. Last reason: " + why;
			qs.RememberFailure(key_of(0, items[i]), why);
			failure = failure.empty() ? why : failure;
		} else {
			qs.RememberRefusal(key_of(0, items[i]), answers[i].error);
		}
		unanswered++;
	}
	if (!failure.empty()) {
		throw InvalidInputException(failure);
	}
	qs.AddSkipped(check ? 0 : unanswered);
	return answers;
}

//! What typed_fill_sure asks about each filled field. One question alone let invented values through in tests;
//! a value must pass both.
struct FieldCheck {
	FieldCheck() {
		supported.text = "the input supports this value for this field";
		invented.text = "this value was made up: the input does not state it";
	}
	Question supported;
	Question invented;
};

//! Why no judge can check a fill of this row, or empty. Asked before the writer is paid.
string CannotCheck(const Routes &judges, const vector<Photo> &photos) {
	FieldCheck check;
	Item item("", &check.supported);
	item.photos = photos;
	for (auto &judge : judges) {
		if (CanAnswer(*judge, item)) {
			return "";
		}
	}
	auto &first = *judges[0];
	auto why = Unsupported(check.supported, photos, first.provider->Caps(), first.profile);
	return "typed_fill_sure needs a decision model that can check this row: " +
	       (why.empty() ? first.provider->PhotosProblem(photos, {}) : why);
}

//! For each row, a struct of how sure the judge is of each field: NULL for a NULL field or an unanswered check. A
//! failed check's reason goes to `errors`.
vector<Value> CheckFields(ClientContext &context, QueryState &qs, const TypedBindData &bind, DataChunk &args,
                          const vector<idx_t> &rows, const vector<Answer> &filled, vector<string> &errors) {
	auto &fields = StructType::GetChildTypes(bind.fields);
	FieldCheck check;
	vector<Item> items;
	vector<pair<idx_t, idx_t>> cells; // which row and field each pair of items is about
	for (idx_t k = 0; k < rows.size(); k++) {
		bool dry = filled[k].error == DRY_RUN;
		if (!filled[k].error.empty() && !dry) {
			continue;
		}
		auto value = dry ? Value(bind.fields) : ReadFilled(filled[k].choice, bind.fields);
		for (idx_t f = 0; f < fields.size(); f++) {
			auto cell = dry ? Value("priced") : StructValue::GetChildren(value)[f];
			if (cell.IsNull()) {
				continue;
			}
			JsonWriter w;
			vector<Photo> photos;
			auto input = yyjson_mut_obj(w.doc);
			yyjson_mut_obj_add(input, w.Str("input"), ValueToJson(w, args.GetValue(0, rows[k]), photos));
			yyjson_mut_obj_add(input, w.Str("field"), w.Str(Str(fields[f].first)));
			yyjson_mut_obj_add(input, w.Str("value"),
			                   cell.type().IsNested() ? ValueToJson(w, cell, photos) : w.Str(cell.ToString()));
			auto text = w.Write(input);
			items.emplace_back(std::move(text), &check.supported);
			items.back().photos = std::move(photos);
			items.push_back(Item(items.back(), &check.invented));
			cells.emplace_back(k, f);
		}
	}
	vector<vector<Value>> sure(rows.size(), vector<Value>(fields.size(), Value(LogicalType::DOUBLE)));
	if (!items.empty()) {
		// The rows were counted when they were filled in; the budget still covers every check.
		auto answers = AnswerAll(context, qs, qs.Prepare(context, Role::JUDGE), bind.mode, items, true);
		for (idx_t c = 0; c < cells.size(); c++) {
			auto &supported = answers[2 * c];
			auto &invented = answers[2 * c + 1];
			if (supported.error.empty() && invented.error.empty()) {
				sure[cells[c].first][cells[c].second] = Value::DOUBLE(MinValue(supported.value, 1.0 - invented.value));
			} else {
				errors[cells[c].first] = "check of '" + Str(fields[cells[c].second].first) + "' " +
				                         (supported.error.empty() ? invented.error : supported.error);
			}
		}
	}
	vector<Value> result;
	for (auto &row : sure) {
		child_list_t<Value> children;
		for (idx_t f = 0; f < fields.size(); f++) {
			children.emplace_back(fields[f].first, row[f]);
		}
		result.push_back(Value::STRUCT(std::move(children)));
	}
	return result;
}

//! typed_fill_agreed: reads each row again until two readings agree, three readings at most. With a second AI it does
//! the second reading, and only a match between the two AIs counts. Without agreement the value is the fullest reading.
//! Returns (value, agreed, readings, error) for each row.
struct Reading {
	Value value;
	bool agreed = false;
	idx_t count = 0;
	string error;
};

vector<Reading> ReadUntilAgreed(ClientContext &context, QueryState &qs, const Routes &routes,
                                optional_ptr<const Routes> second, const TypedBindData &bind, const vector<Item> &items,
                                const vector<Answer> &first) {
	constexpr idx_t MOST_READINGS = 3;
	// A failed extra reading only leaves the row open; it must not end the query while two others may still agree.
	auto mode = bind.mode == OnStop::ERROR ? OnStop::NULLS : bind.mode;
	vector<Reading> result(items.size());
	struct Seen {
		string essence;
		bool by_second;
	};
	vector<vector<Seen>> seen(items.size());
	auto add = [&](idx_t i, const Answer &answer, bool by_second) {
		auto &row = result[i];
		if (!answer.error.empty()) {
			row.error = answer.error;
			return;
		}
		auto value = ReadFilled(answer.choice, bind.fields);
		auto essence = Essence(value);
		row.count++;
		for (auto &other : seen[i]) {
			row.agreed = row.agreed || (other.essence == essence && (!second || other.by_second != by_second));
		}
		if (row.agreed || seen[i].empty() || CountFilled(value) > CountFilled(row.value)) {
			row.value = std::move(value);
		}
		seen[i].push_back({std::move(essence), by_second});
	};
	for (idx_t i = 0; i < items.size(); i++) {
		add(i, first[i], false);
	}
	for (idx_t n = 1; n < MOST_READINGS; n++) {
		bool by_second = second && n == 1;
		vector<idx_t> open;
		for (idx_t i = 0; i < items.size(); i++) {
			// Without the second AI's reading, the first AI could only agree with itself.
			bool pointless = second && n > 1 && result[i].count < 2 && result[i].error != DRY_RUN;
			if (first[i].error == DRY_RUN || (first[i].error.empty() && !result[i].agreed && !pointless)) {
				open.push_back(i);
			}
		}
		vector<Question> questions(open.size()); // sized once: the items point into it
		vector<Item> again;
		for (idx_t k = 0; k < open.size(); k++) {
			questions[k] = *items[open[k]].question;
			questions[k].reading = by_second ? 0 : second ? n - 1 : n;
			again.push_back(items[open[k]]);
			again.back().question = &questions[k];
		}
		if (open.empty()) {
			break;
		}
		auto answers = AnswerAll(context, qs, by_second ? *second : routes, mode, again, true);
		for (idx_t k = 0; k < open.size(); k++) {
			add(open[k], answers[k], by_second);
		}
	}
	for (auto &row : result) {
		if (row.agreed) {
			row.error.clear(); // two good readings outweigh a failed one
		} else if (bind.mode == OnStop::ERROR && row.count > 0 && !row.error.empty() && row.error != DRY_RUN) {
			throw InvalidInputException("typed_ai: typed_fill_agreed could not finish reading a row again: %s",
			                            row.error);
		}
	}
	return result;
}

//! What a `_sure` or `_agreed` function returns for a row with no answer: the reason, where there is room for it.
Value NoAnswer(const LogicalType &type, const string &error, OnStop mode) {
	if (error.empty() || mode != OnStop::ROW) {
		return Value(type);
	}
	child_list_t<Value> parts;
	for (auto &child : StructType::GetChildTypes(type)) {
		parts.emplace_back(child.first, Str(child.first) == "error" ? Value(error) : Value(child.second));
	}
	return Value::STRUCT(std::move(parts));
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
	auto kind = KindOf(bind.shape);
	auto &routes = qs.Prepare(context, bind.shape == Shape::FILL_AGREED           ? Role::FIRST_READER
	                                   : kind == Kind::TEXT || kind == Kind::FILL ? Role::WRITE
	                                                                              : Role::JUDGE);
	auto judges = bind.shape == Shape::FILL_SURE ? &qs.Prepare(context, Role::JUDGE) : nullptr;
	auto second = bind.shape == Shape::FILL_AGREED && !qs.settings.second_profile_name.empty()
	                  ? &qs.Prepare(context, Role::SECOND_READER)
	                  : nullptr;
	auto &route = *routes[0];
	auto caps = route.provider->Caps();
	vector<Asked> questions(rows);        // sized once: the items point into it
	vector<vector<Answer>> answers(rows); // one per question
	vector<pair<idx_t, idx_t>> places;    // the row and question each item is about
	vector<idx_t> asked;                  // the row of each item
	vector<Item> items;

	idx_t previous = rows; // the last row whose question was read
	for (idx_t row = 0; row < rows; row++) {
		if (is_null[row]) {
			continue; // NULL in, NULL out, no call
		}
		// Rows usually share one question; reuse it, so option pictures are read and held once.
		if (previous < rows && SameQuestion(args, previous, row)) {
			questions[row] = questions[previous];
		} else {
			questions[row] = QuestionsAt(bind, args, row, idx_t(qs.settings.max_output_tokens));
			for (auto &question : questions[row].questions) {
				CheckQuestion(question, caps, route.profile.provider);
				CheckProvider(question, *route.provider, route.profile);
				if (second) {
					auto &other = *(*second)[0];
					CheckProvider(question, *other.provider, other.profile, "typed_second_profile");
					CheckQuestion(question, other.provider->Caps(), other.profile.provider);
				}
				if (bind.shape == Shape::PICK_SURE) {
					CheckNoRepeats(question.options);
				}
			}
		}
		previous = row;
		auto &row_questions = questions[row].questions;
		answers[row].resize(row_questions.size());
		vector<Photo> photos;
		auto input = InputText(args.GetValue(0, row), photos);
		auto why = Unsupported(row_questions[0], photos, caps, route.profile); // the same for each of its questions
		if (why.empty() && judges && !photos.empty()) {
			why = CannotCheck(*judges, photos);
		}
		if (!why.empty()) {
			if (bind.mode == OnStop::ERROR) {
				throw InvalidInputException("typed_ai: %s", why);
			}
			for (auto &answer : answers[row]) {
				answer.error = "skipped: " + why;
			}
			qs.AddSkipped(row_questions.size());
			continue;
		}
		for (idx_t n = 0; n < row_questions.size(); n++) {
			places.emplace_back(row, n);
			asked.push_back(row);
			if (n > 0) {
				items.push_back(Item(items.back(), &row_questions[n]));
				continue;
			}
			items.emplace_back(std::move(input), &row_questions[n]);
			items.back().photos = std::move(photos);
		}
	}

	auto got = AnswerAll(context, qs, routes, bind.mode, items, false);
	auto &type = result.GetType();
	if (bind.shape == Shape::FILL_SURE || bind.shape == Shape::FILL_AGREED) {
		for (idx_t row = 0; row < rows; row++) {
			result.SetValue(row, NoAnswer(type, is_null[row] ? "" : answers[row][0].error, bind.mode));
		}
		bool judged = bind.shape == Shape::FILL_SURE;
		vector<string> errors(asked.size());
		vector<Value> sure;
		vector<Reading> readings;
		if (judged) {
			sure = CheckFields(context, qs, bind, args, asked, got, errors);
		} else {
			readings = ReadUntilAgreed(context, qs, routes, second, bind, items, got);
		}
		for (idx_t k = 0; k < asked.size(); k++) {
			if (!got[k].error.empty()) {
				result.SetValue(asked[k], NoAnswer(type, got[k].error, bind.mode));
				continue;
			}
			child_list_t<Value> parts;
			if (judged) {
				parts.emplace_back("value", ReadFilled(got[k].choice, bind.fields));
				parts.emplace_back("sure", sure[k]);
			} else {
				parts.emplace_back("value", readings[k].value);
				parts.emplace_back("agreed", Value::BOOLEAN(readings[k].agreed));
				parts.emplace_back("readings", Value::BIGINT(int64_t(readings[k].count)));
				errors[k] = readings[k].error;
				if (errors[k] == DRY_RUN) { // the first reading was saved; the others were only priced
					result.SetValue(asked[k], NoAnswer(type, DRY_RUN, bind.mode));
					continue;
				}
			}
			if (bind.mode == OnStop::ROW) {
				parts.emplace_back("error", errors[k].empty() ? Value(LogicalType::VARCHAR) : Value(errors[k]));
			}
			result.SetValue(asked[k], Value::STRUCT(std::move(parts)));
		}
		return;
	}
	for (idx_t k = 0; k < places.size(); k++) {
		answers[places[k].first][places[k].second] = std::move(got[k]);
	}
	for (idx_t row = 0; row < rows; row++) {
		if (is_null[row]) {
			result.SetValue(row, Value(type));
		} else if (bind.shape == Shape::PICK_SURE) {
			result.SetValue(row, PickSure(type, questions[row].questions[0], answers[row][0], bind.mode));
		} else if (bind.shape == Shape::ASK) {
			MutableData<string_t>(result)[row] =
			    StringVector::AddString(result, AskResult(questions[row], answers[row]));
		} else {
			double threshold =
			    args.ColumnCount() > 2 && bind.shape == Shape::IS ? args.GetValue(2, row).GetValue<double>() : 0.5;
			if (threshold < 0 || threshold > 1) {
				throw InvalidInputException("typed_ai: the threshold must be between 0 and 1; it is %f", threshold);
			}
			result.SetValue(row, ResultValue(bind, type, answers[row][0], threshold));
		}
	}
}

LogicalType ReturnType(Shape shape, OnStop mode, const LogicalType &fields) {
	if (shape == Shape::IS) {
		return LogicalType::BOOLEAN;
	}
	if (shape == Shape::ASK) {
		return LogicalType::JSON();
	}
	child_list_t<LogicalType> parts;
	if (shape == Shape::FILL_SURE) {
		child_list_t<LogicalType> sure;
		for (auto &field : StructType::GetChildTypes(fields)) {
			sure.emplace_back(field.first, LogicalType::DOUBLE);
		}
		parts = {{"value", fields}, {"sure", LogicalType::STRUCT(std::move(sure))}};
	} else if (shape == Shape::FILL_AGREED) {
		parts = {{"value", fields}, {"agreed", LogicalType::BOOLEAN}, {"readings", LogicalType::BIGINT}};
	} else if (shape == Shape::PICK_SURE) {
		parts = {{"value", LogicalType::VARCHAR},
		         {"sure", LogicalType::DOUBLE},
		         {"odds", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE)}};
	}
	if (!parts.empty()) {
		if (mode == OnStop::ROW) {
			parts.emplace_back("error", LogicalType::VARCHAR);
		}
		return LogicalType::STRUCT(std::move(parts));
	}
	auto value = shape == Shape::PICK || shape == Shape::TEXT ? LogicalType::VARCHAR
	             : shape == Shape::BOX                        ? BoxType()
	             : shape == Shape::FILL                       ? fields
	                                                          : LogicalType::DOUBLE;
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
	if (KindOf(shape) == Kind::PICK || shape == Shape::SCORE) {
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

//! `QUIET`: typed_compare's own calls, which leave a row with no answer empty whatever typed_on_stop says.
template <Shape SHAPE, bool QUIET, class FUNCTION>
unique_ptr<FunctionData> BindShape(ClientContext &context, FUNCTION &function,
                                   vector<unique_ptr<Expression>> &arguments) {
	Arguments(function)[0] = ExprType(*arguments[0]); // any input type; rows arrive as structs
	auto bind = make_uniq<TypedBindData>(SHAPE, QUIET ? OnStop::NULLS : Settings::ReadOnStop(context));
	if (KindOf(SHAPE) == Kind::FILL) {
		Arguments(function)[2] = ExprType(*arguments[2]);
		bind->fields = ReadFields(
		    context, arguments[2]->IsFoldable() ? ExpressionExecutor::EvaluateScalar(context, *arguments[2]) : Value());
	}
	function.SetReturnType(ReturnType(SHAPE, bind->mode, bind->fields));
	CheckConstants(context, SHAPE, arguments);
	return std::move(bind);
}

#ifdef TYPED_AI_DUCKDB_V2
template <Shape SHAPE, bool QUIET>
unique_ptr<FunctionData> Bind(BindScalarFunctionInput &input) {
	return BindShape<SHAPE, QUIET>(input.GetClientContext(), input.GetBoundFunction(), input.GetArguments());
}
#else
template <Shape SHAPE, bool QUIET>
unique_ptr<FunctionData> Bind(ClientContext &context, ScalarFunction &function,
                              vector<unique_ptr<Expression>> &arguments) {
	return BindShape<SHAPE, QUIET>(context, function, arguments);
}
#endif

template <Shape SHAPE, bool QUIET = false>
ScalarFunction Make(const string &name, vector<LogicalType> arguments) {
	// CONSISTENT (the default) and never VOLATILE: VOLATILE made ORDER BY .. LIMIT 10 judge every row.
	ScalarFunction function(Id(name), std::move(arguments), LogicalType::ANY, Execute, Bind<SHAPE, QUIET>);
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
	add("writes_text", LogicalType::BOOLEAN);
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
		                   price.Known() ? Value::DOUBLE(price.in) : Value(LogicalType::DOUBLE),
		                   Value::BOOLEAN(caps.writes)};
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
	}
	output.SetCardinality(count);
}

// ---- typed_log() ----

struct LogState : public GlobalTableFunctionState {
	vector<LogEntry> entries;
	idx_t next = 0;
};

unique_ptr<FunctionData> LogBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                 NameList &names) {
	auto add = [&](const string &name, const LogicalType &type) {
		names.push_back(Id(name));
		types.push_back(type);
	};
	add("log_id", LogicalType::BIGINT);
	add("logged_at", LogicalType::TIMESTAMP_TZ);
	add("query_id", LogicalType::BIGINT);
	add("tag", LogicalType::VARCHAR);
	add("profile", LogicalType::VARCHAR);
	add("model", LogicalType::VARCHAR);
	add("kind", LogicalType::VARCHAR);
	add("question", LogicalType::VARCHAR);
	add("rows", LogicalType::BIGINT);
	add("rows_answered", LogicalType::BIGINT);
	add("rows_refused", LogicalType::BIGINT);
	add("outcome", LogicalType::VARCHAR);
	add("first_status", LogicalType::INTEGER);
	add("http_status", LogicalType::INTEGER);
	add("attempts", LogicalType::BIGINT);
	add("wait_seconds", LogicalType::DOUBLE);
	add("seconds", LogicalType::DOUBLE);
	add("last_try_seconds", LogicalType::DOUBLE);
	add("input_tokens", LogicalType::BIGINT);
	add("output_tokens", LogicalType::BIGINT);
	add("usd", LogicalType::DOUBLE);
	add("usd_is_estimate", LogicalType::BOOLEAN);
	add("backup_of", LogicalType::VARCHAR);
	add("request_id", LogicalType::VARCHAR);
	add("error", LogicalType::VARCHAR);
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> LogInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LogState>();
	state->entries = DatabaseState::Get(context).LogSnapshot();
	return std::move(state);
}

void LogScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LogState>();
	idx_t count = 0;
	for (; state.next < state.entries.size() && count < STANDARD_VECTOR_SIZE; state.next++, count++) {
		auto &e = state.entries[state.next];
		// A line that is not about a request has no tries, times or cost: NULL there, so it never reads as free or
		// fast.
		bool sent = e.attempts > 0;
		auto count_of = [](idx_t n) {
			return Value::BIGINT(int64_t(n));
		};
		auto text = [](const string &s) {
			return s.empty() ? Value(LogicalType::VARCHAR) : Value(s);
		};
		auto status = [](int code) {
			return code ? Value::INTEGER(code) : Value(LogicalType::INTEGER);
		};
		auto number = [&](double n) {
			return sent ? Value::DOUBLE(n) : Value(LogicalType::DOUBLE);
		};
		vector<Value> row {count_of(e.id),
		                   Value::TIMESTAMPTZ(timestamp_tz_t(e.at)),
		                   count_of(e.query_id),
		                   text(e.tag),
		                   text(e.profile),
		                   text(e.model),
		                   text(e.kind),
		                   text(e.question),
		                   count_of(e.rows),
		                   count_of(e.rows_answered),
		                   count_of(e.rows_refused),
		                   Value(e.outcome),
		                   status(e.first_status),
		                   status(e.http_status),
		                   count_of(e.attempts),
		                   number(e.wait_seconds),
		                   number(e.seconds),
		                   number(e.last_try_seconds),
		                   count_of(e.usage.input_tokens),
		                   count_of(e.usage.output_tokens),
		                   number(e.usd),
		                   sent ? Value::BOOLEAN(e.usd_is_estimate) : Value(LogicalType::BOOLEAN),
		                   text(e.backup_of),
		                   text(e.request_id),
		                   text(e.error)};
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
	add("last_query_by_backup", LogicalType::BIGINT);
	add("last_query_usd", LogicalType::DOUBLE);
	add("last_query_from_cache", LogicalType::BIGINT);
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
	                   text(counters.last_error),
	                   Value::BIGINT(int64_t(last.rows_by_backup)),
	                   Value::DOUBLE(last.spent_usd),
	                   Value::BIGINT(int64_t(last.rows_from_cache))};
	for (idx_t col = 0; col < row.size(); col++) {
		output.SetValue(col, 0, row[col]);
	}
	output.SetCardinality(1);
}

// ---- typed_compare() ----

//! Plain SQL over two quiet functions, so it uses the same saved answers, budget and log as everything else.
const DefaultTableMacro COMPARE = {DEFAULT_SCHEMA,
                                   "typed_compare",
                                   {"tbl", "wordings", nullptr},
                                   {{"options", "[]::VARCHAR[]"}, {"sure_at", "0.6"}, {nullptr, nullptr}},
                                   R"(
WITH typed_compare_given AS (
    SELECT t.input, t.answer::VARCHAR AS given,
        CASE WHEN len(options) = 0 THEN try_cast(t.answer::VARCHAR AS BOOLEAN)::VARCHAR
             WHEN list_contains(options::VARCHAR[], t.answer::VARCHAR) THEN t.answer::VARCHAR END AS answer
    FROM query_table(tbl) AS t
), asked AS (
    SELECT w.wording, g.answer,
        __typed_prob(CASE WHEN len(options) = 0 THEN g.input END, w.wording) AS yes,
        __typed_pick_sure(CASE WHEN len(options) > 0 THEN g.input END, w.wording,
            CASE WHEN len(options) > 0 THEN options::VARCHAR[] END) AS pick
    FROM (SELECT DISTINCT unnest(wordings) AS wording) AS w CROSS JOIN typed_compare_given AS g
    -- Looks at every answer first, so a bad one stops the query before anything is sent.
    WHERE (SELECT CASE WHEN count(*) > 0 THEN error('typed_compare: every row needs a right answer that is '
        || CASE WHEN len(options) = 0 THEN 'true or false' ELSE 'one of the options' END
        || '; one is ' || coalesce(any_value(given), 'NULL')) IS NULL ELSE true END
        FROM typed_compare_given WHERE answer IS NULL)
), judged AS (
    SELECT wording, coalesce(pick.value, (yes >= 0.5)::VARCHAR) = answer AS correct,
        coalesce(pick.sure, greatest(yes, 1 - yes)) AS sure
    FROM asked
)
SELECT wording, count(*) AS n_asked,
    count(*) FILTER (sure >= sure_at AND correct) AS n_right,
    count(*) FILTER (sure >= sure_at AND NOT correct) AS n_wrong,
    count(*) FILTER (sure < sure_at) AS n_unsure,
    count(*) FILTER (sure IS NULL) AS n_unanswered
FROM judged GROUP BY wording ORDER BY n_right DESC, n_wrong, wording)"};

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
	ScalarFunctionSet pick_sure_set("typed_pick_sure");
	pick_sure_set.AddFunction(
	    Make<Shape::PICK_SURE>("typed_pick_sure", {LogicalType::ANY, LogicalType::VARCHAR, list}));
	pick_sure_set.AddFunction(
	    Make<Shape::PICK_SURE>("typed_pick_sure", {LogicalType::ANY, LogicalType::VARCHAR,
	                                               LogicalType::MAP(LogicalType::VARCHAR, LogicalType::BLOB)}));
	loader.RegisterFunction(Described<Scalar>(
	    pick_sure_set, "typed_pick, plus how sure the AI is: r.value, r.sure, and r.odds for every option",
	    "typed_pick_sure(item, 'which shelf?', ['food', 'tools', 'other'])"));
	loader.RegisterFunction(Make<Shape::PROB, true>("__typed_prob", {LogicalType::ANY, LogicalType::VARCHAR}));
	loader.RegisterFunction(
	    Make<Shape::PICK_SURE, true>("__typed_pick_sure", {LogicalType::ANY, LogicalType::VARCHAR, list}));
	auto compare = DefaultTableFunctionGenerator::CreateTableMacroInfo(COMPARE);
	FunctionDescription compare_help;
	compare_help.description = "Tries several wordings of a question on a table with the columns input and answer, and "
	                           "counts right, wrong and unsure answers for each";
	compare_help.examples = {"FROM typed_compare(tests, ['is it urgent?', 'is it needed today?'])"};
	compare->descriptions.push_back(compare_help);
	loader.RegisterFunction(*compare);
	loader.RegisterFunction(
	    Described<Scalar>(Make<Shape::SCORE>("typed_score", {LogicalType::ANY, LogicalType::VARCHAR, list}),
	                      "A rating: 0 for the first level, 1 for the next, and so on",
	                      "typed_score(answer, 'how helpful is it?', ['not', 'a bit', 'very'])"));
	loader.RegisterFunction(Described<Scalar>(Make<Shape::ASK>("typed_ask", {LogicalType::ANY, LogicalType::VARCHAR}),
	                                          "The full answer as JSON, with the odds for every option; \"questions\" "
	                                          "asks several at once",
	                                          "typed_ask(note, '{\"v\": 1, \"type\": \"pick\", \"question\": \"how "
	                                          "urgent?\", \"options\": [\"now\", \"later\"]}')"));
	loader.RegisterFunction(
	    Described<Scalar>(Make<Shape::BOX>("typed_box", {LogicalType::ANY, LogicalType::VARCHAR}),
	                      "Where something is in a photo: box edges from 0 to 1, and confidence (Jev only)",
	                      "typed_box(content, 'the coffee mug')"));
	loader.RegisterFunction(Described<Scalar>(Make<Shape::TEXT>("typed_text", {LogicalType::ANY, LogicalType::VARCHAR}),
	                                          "Text a chat model writes about the row, as it is",
	                                          "typed_text(note, 'write a one-line notice')"));
	loader.RegisterFunction(Described<Scalar>(
	    Make<Shape::FILL>("typed_fill", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::ANY}),
	    "Fields a chat model fills in from the row, as a struct of the types you name",
	    "typed_fill(note, 'describe the lost item', {item: 'VARCHAR', lost_on: 'DATE', kind: ['bag', 'phone']})"));
	loader.RegisterFunction(Described<Scalar>(
	    Make<Shape::FILL_AGREED>("typed_fill_agreed", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::ANY}),
	    "typed_fill, read again until two readings agree, three at most: finds lines a single reading left out",
	    "typed_fill_agreed(page, 'list every price', {lines: 'STRUCT(item VARCHAR, price DOUBLE)[]'})"));
	loader.RegisterFunction(Described<Scalar>(
	    Make<Shape::FILL_SURE>("typed_fill_sure", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::ANY}),
	    "typed_fill, plus how sure a decision AI is of each field: r.value.item and r.sure.item, from 0 to 1",
	    "typed_fill_sure(note, 'describe the lost item', {item: 'VARCHAR', lost_on: 'DATE'})"));
	loader.RegisterFunction(Described<CreateTableFunctionInfo>(
	    TableFunction(Id("typed_usage"), {}, UsageScan, UsageBind, UsageInit),
	    "What has been spent, the limit, and how many answers were reused", "FROM typed_usage()"));
	loader.RegisterFunction(Described<CreateTableFunctionInfo>(
	    TableFunction(Id("typed_log"), {}, LogScan, LogBind, LogInit),
	    "Every request: which AI, how long, the cost, and the full error. Never the text of a row",
	    "FROM typed_log() WHERE error IS NOT NULL"));
	loader.RegisterFunction(Described<CreateTableFunctionInfo>(
	    TableFunction(Id("typed_providers"), {}, ProvidersScan, ProvidersBind, ProvidersInit),
	    "What each AI provider can do, its limits and price", "FROM typed_providers()"));
}

} // namespace typed_ai
} // namespace duckdb
