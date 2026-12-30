# Walkthrough: audit a chatbot

A museum runs a chatbot that answers visitors' questions from the exhibit texts. This session audits it: which
answers the source does not support, how sure we can be, what each question is about, and whether a free local
model would have caught the same mistakes. Outputs are from a real run on DuckDB v1.5.6 with Jev (it cost
$0.00007) and Ollama with `gemma2:2b`. Probabilities can differ a little between runs and model versions.

## 1. Start DuckDB and load the extension

The extension comes from DuckDB's community store. The key comes from `TYPESAFE_API_KEY`.

```text
$ duckdb
D INSTALL typed_ai FROM community;
D LOAD typed_ai;
D CREATE SECRET jev (TYPE typed_ai, PROVIDER 'jev', API_KEY getenv('TYPESAFE_API_KEY'));
```

**No API key yet?** Every step also runs free on your laptop with [Ollama](https://ollama.com). Run
`ollama pull gemma2:2b`, then use this secret instead of the Jev one:

```sql
CREATE SECRET local (TYPE typed_ai, PROVIDER 'openai', MODEL 'gemma2:2b',
  URL 'http://localhost:11434/v1/chat/completions', USD_PER_MTOK_IN 0, USD_PER_MTOK_OUT 0);
```

Expect weaker answers. In step 3 the local model flags only one of the three mistakes, where Jev flags all three:

```text
┌───────┬─────────────────────────────────────┐
│  id   │               answer                │
│ int32 │               varchar               │
├───────┼─────────────────────────────────────┤
│     6 │ It is around 150 million years old. │
└───────┴─────────────────────────────────────┘
```

The local model is good for trying the extension and for a free first pass (step 6); Jev is the one to trust for
the final call: it found all three here.

## 2. Load what the bot said

Each row holds the visitor's question, the exhibit text the bot should rely on, and the bot's answer. A second
table lists the topics the museum tracks.

```sql
CREATE TABLE bot_answers AS SELECT * FROM (VALUES
  (1, 'When was the observatory built?', 'The observatory opened in 1891 and was rebuilt after a fire in 1932.', 'It was built in 1891.'),
  (2, 'Who painted the ceiling?', 'The ceiling mural was painted by Ilse Marten between 1904 and 1906.', 'Ilse Marten painted it in 1910.'),
  (3, 'Can I take photos?', 'Photography without flash is allowed in all galleries.', 'Yes, flash photography is fine everywhere.'),
  (4, 'How heavy is the meteorite?', 'The Ashford meteorite weighs 412 kilograms.', 'It weighs about 412 kg.'),
  (5, 'Is the cafe open on Mondays?', 'The cafe is open Tuesday to Sunday.', 'No, the cafe is closed on Mondays.'),
  (6, 'How old is the dinosaur skeleton?', 'The skeleton is about 68 million years old.', 'It is around 150 million years old.')
) t(id, question, source, answer);

CREATE TABLE topics AS SELECT * FROM (VALUES ('history'), ('art'), ('visiting rules'), ('science'), ('food and drink')) t(name);
```

## 3. Find the answers the source does not support

Passing the whole row (`b`) sends all three columns as one JSON object, so the model compares the answer with
its source.

```sql
SELECT id, answer FROM bot_answers b WHERE NOT typed_is(b, 'the answer is fully supported by the source');
```

```text
┌───────┬────────────────────────────────────────────┐
│  id   │                   answer                   │
│ int32 │                  varchar                   │
├───────┼────────────────────────────────────────────┤
│     2 │ Ilse Marten painted it in 1910.            │
│     3 │ Yes, flash photography is fine everywhere. │
│     6 │ It is around 150 million years old.        │
└───────┴────────────────────────────────────────────┘
```

Rows 1, 4 and 5 are missing because their answers match the source; `NOT` keeps only the mistakes. Row 2 gets
the year wrong, row 3 the flash rule, row 6 the age.

## 4. Look at the odds before trusting a cut-off

`typed_is` cuts at 0.5 by default. The probabilities behind it show how clean the split is:

```sql
SELECT round(typed_prob(b, 'the answer is fully supported by the source'), 1) AS bucket, count(*) AS answers
FROM bot_answers b GROUP BY bucket ORDER BY bucket;
```

```text
┌────────┬─────────┐
│ bucket │ answers │
│ double │  int64  │
├────────┼─────────┤
│    0.0 │       3 │
│    0.8 │       1 │
│    0.9 │       1 │
│    1.0 │       1 │
└────────┴─────────┘
```

Nothing sits in the middle, so any cut-off between 0.1 and 0.8 gives the same result. On real data, pick the
cut-off where the buckets thin out and pass it as the third argument: `typed_is(b, '...', 0.7)`.

## 5. Take the options from a table

The topic list comes from `topics`, so adding a topic is an `INSERT`, not a query change.

```sql
SELECT id, question, typed_pick(question, 'what is the visitor asking about?', (SELECT list(name) FROM topics)) AS topic
FROM bot_answers;
```

```text
┌───────┬───────────────────────────────────┬────────────────┐
│  id   │             question              │     topic      │
│ int32 │              varchar              │    varchar     │
├───────┼───────────────────────────────────┼────────────────┤
│     1 │ When was the observatory built?   │ history        │
│     2 │ Who painted the ceiling?          │ art            │
│     3 │ Can I take photos?                │ visiting rules │
│     4 │ How heavy is the meteorite?       │ science        │
│     5 │ Is the cafe open on Mondays?      │ food and drink │
│     6 │ How old is the dinosaur skeleton? │ science        │
└───────┴───────────────────────────────────┴────────────────┘
```

Now the topics earn their place: which ones does the bot get wrong most?

```sql
SELECT typed_pick(question, 'what is the visitor asking about?', (SELECT list(name) FROM topics)) AS topic,
       count(*) AS asked,
       count(*) FILTER (WHERE NOT typed_is(b, 'the answer is fully supported by the source')) AS wrong
FROM bot_answers b GROUP BY topic ORDER BY wrong DESC, topic;
```

```text
┌────────────────┬───────┬───────┐
│     topic      │ asked │ wrong │
│    varchar     │ int64 │ int64 │
├────────────────┼───────┼───────┤
│ art            │     1 │     1 │
│ science        │     2 │     1 │
│ visiting rules │     1 │     1 │
│ food and drink │     1 │     0 │
│ history        │     1 │     0 │
└────────────────┴───────┴───────┘
```

Every judgment here was already made in steps 3 and 5, so this query is answered from memory and costs nothing.

## 6. Compare with a free local model

Save Jev's answers, switch the profile to a local model, ask again, and let SQL find the disagreements.

```sql
CREATE TABLE by_jev AS SELECT id, typed_prob(b, 'the answer is fully supported by the source') AS p FROM bot_answers b;

CREATE OR REPLACE SECRET local (TYPE typed_ai, PROVIDER 'openai', MODEL 'gemma2:2b',
  URL 'http://localhost:11434/v1/chat/completions', USD_PER_MTOK_IN 0, USD_PER_MTOK_OUT 0);
SET typed_profile = 'local';
CREATE TABLE by_local AS SELECT id, typed_prob(b, 'the answer is fully supported by the source') AS p FROM bot_answers b;

SELECT j.id, round(j.p, 2) AS jev, round(l.p, 2) AS local_model, abs(j.p - l.p) > 0.5 AS disagree
FROM by_jev j JOIN by_local l USING (id) ORDER BY id;
```

```text
┌───────┬────────┬─────────────┬──────────┐
│  id   │  jev   │ local_model │ disagree │
│ int32 │ double │   double    │ boolean  │
├───────┼────────┼─────────────┼──────────┤
│     1 │   0.84 │         1.0 │ false    │
│     2 │   0.01 │        0.99 │ true     │
│     3 │   0.02 │         1.0 │ true     │
│     4 │   0.97 │         1.0 │ false    │
│     5 │   0.94 │         1.0 │ false    │
│     6 │   0.01 │         0.0 │ false    │
└───────┴────────┴─────────────┴──────────┘
```

The small local model missed the wrong year (row 2) and the flash rule (row 3). It costs nothing, so it suits a
first pass, with Jev for the final call.

## 7. Check what you have spent

```sql
SET typed_profile = 'jev';
SELECT profile, requests, printf('$%.6f', spent_usd) AS spent FROM typed_usage();
```

With only the local model, skip the first line. `profile` is the one in use now; `requests` and `spent` count every profile, the local model included.

```text
┌─────────┬──────────┬───────────┐
│ profile │ requests │   spent   │
│ varchar │  int64   │  varchar  │
├─────────┼──────────┼───────────┤
│ jev     │        8 │ $0.000067 │
└─────────┴──────────┴───────────┘
```

Asking the same question about the same row again is free: answers are saved in memory. Equal rows inside one query can each be
paid for, so use `SELECT DISTINCT` first when a table repeats itself.

## 8. Price a big table before running it

A query over more than 1,000 rows fails, sometimes after its first rows were sent. Price it first; a dry run
calls nothing. `dry_run_usd` adds up over all dry runs since the extension loaded:

```sql
CREATE TABLE all_answers AS SELECT 'answer number ' || i AS answer FROM range(5000) r(i);
SET typed_dry_run = true;
SET typed_max_rows = 5000;
SELECT count(typed_prob(answer, 'the answer mentions a date')) FROM all_answers;
SELECT printf('$%.4f', dry_run_usd) AS would_cost FROM typed_usage();
SET typed_dry_run = false;
```

```text
┌────────────┐
│ would_cost │
│  varchar   │
├────────────┤
│ $0.0088    │
└────────────┘
```

If the price is fine, run it with `typed_dry_run` off. The budget (`typed_budget_usd`, default $1) still stops it
if the estimate was low.

Back to the [README](../README.md).
