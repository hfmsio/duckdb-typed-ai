# typed_ai

Put AI to work on every row of a DuckDB table, in SQL. It fills columns from text or photos, writes replies, answers
yes or no, picks one of your options, and rates. A second AI can check what the first one wrote, and spending stops at $1
until you raise it.

See it in three minutes, from a first question to two AIs that must agree. Every answer is from a real run:

https://github.com/user-attachments/assets/99a839f5-014c-43a0-9e2c-ab4c81cd9952

| AI | Kind | Decides and checks | Fills and writes | Reads photos | Finds things in photos | `PROVIDER` |
| --- | --- | :-: | :-: | :-: | :-: | --- |
| [TypeSafe Jev](https://docs.typesafe.ai) | decision | ✓ | | ✓ | ✓ | `jev` |
| [Google Decisions API](https://aistudio.google.com/docs/decisions-api) | decision | ✓ | | ✓ | | `gemini` |
| [OpenAI Decisions API](https://developers.openai.com/api/docs/guides/decisions) | decision | ✓ | | ✓ | | `openai_decisions` |
| OpenAI chat models, such as `gpt-4.1-mini` | general purpose | ✓ ¹ | ✓ | ✓ ² | | `openai` |
| Google Gemini chat models | general purpose | | ✓ | ✓ ² | | `openai` |
| Local models with Ollama, free and private | general purpose | ✓ ¹ | ✓ ³ | ³ | | `openai` |
| Any other service with an OpenAI-style URL | general purpose | ✓ ¹ | ✓ ³ | ³ | | `openai` |

¹ When the model returns `logprobs`; reasoning models often do not. ² When filling and writing. ³ Depends on the model.
Prices and setup: [Choose your AI](#choose-your-ai).

Three letters reach a lost property desk. One query reads them, sorts them and answers them:

```sql
CREATE TABLE letters AS FROM (VALUES
  ('Priya', 'I left my grey rucksack on the 08:15 to Leeds on 3 March 2026. My passport is in it and I fly tonight!'),
  ('Tom',   'Black leather wallet, lost in the cafe on 2 March 2026. No rush, I have cancelled the cards.'),
  ('Mei',   'My daughter left her blue teddy bear in the waiting room yesterday. She cannot sleep without it.')
) t(owner, note);

SELECT owner,
       unnest(typed_fill(note, 'read the letter', {item: 'VARCHAR', place: 'VARCHAR'})),        -- fill columns
       typed_prob(note, 'the owner needs this back today') AS urgent,                           -- decide
       typed_text(note, 'reply in one short, kind sentence: we are looking for it') AS reply    -- write
FROM letters ORDER BY urgent DESC;
```

| owner | item | place | urgent | reply |
| --- | --- | --- | --- | --- |
| Priya | grey rucksack | 08:15 to Leeds | 0.93 | We are looking for your grey rucksack and will do our best to find it quickly. |
| Mei | blue teddy bear | waiting room | 0.78 | We are looking for the blue teddy bear and will let you know as soon as we find it. |
| Tom | Black leather wallet | cafe | 0.09 | We are currently looking for your black leather wallet and will keep you updated. |

## Contents

| Start here | |
| --- | --- |
| [Install](#install) | two minutes, one key is enough |
| [Two kinds of AI](#two-kinds-of-ai-one-set-of-functions) | who writes, who decides |
| [All functions](#all-functions) | the full list on one screen |

| I want to | Go to |
| --- | --- |
| get columns out of messy text | [1. Turn letters into columns](#1-turn-letters-into-columns) |
| read a long list or a scan and miss nothing | [2. Read a long page twice](#2-read-a-long-page-twice) |
| write a reply, a summary or a title for each row | [3. Write back](#3-write-back) |
| filter, sort, route or rate rows by what they mean | [4. Sort and decide](#4-sort-and-decide) |
| ask a whole list of questions about each row | [4. Ask many things at once](#ask-many-things-at-once) |
| work with photos | [5. Match letters to photos](#5-match-letters-to-photos) |
| get better answers from the same AI | [6. Find the best wording](#6-find-the-best-wording) |
| see cost and errors, or add a backup AI | [7. See what happened](#7-see-what-happened) |

| Before production | |
| --- | --- |
| [Choose your AI](#choose-your-ai) | Jev, Google, OpenAI, or a free one on your own computer |
| [Before you run it on real data](#before-you-run-it-on-real-data) | price a job, limits, what happens when it stops, privacy |
| [Reference](#reference) | every setting, log columns, build and test |

## Install

```sql
INSTALL typed_ai FROM community;
LOAD typed_ai;

-- A chat model fills and writes
CREATE SECRET writer (TYPE typed_ai, PROVIDER 'openai', MODEL 'gpt-4.1-mini', API_KEY 'your OpenAI key',
  USD_PER_MTOK_IN 0.40, USD_PER_MTOK_OUT 1.60);   -- check your model's price
SET typed_text_profile = 'writer';

-- A decision model decides, and checks what the chat model wrote
CREATE SECRET jev (TYPE typed_ai, PROVIDER 'jev', API_KEY 'your Jev key');
SET typed_profile = 'jev';
```

One key is enough to start: with only `writer`, the chat model decides too. With only `jev` you can decide, but not fill
or write. No key at all? Use a [free model on your own computer](#choose-your-ai).

For DuckDB 1.5.6 and 2.0.1 on Linux, macOS and Windows (no Intel Mac build for 2.0.1, no browser build).

## Two kinds of AI, one set of functions

```text
                     ┌─ chat model ────── fills columns, writes text ──┐
 your rows ──────────┤                                                 ├──> typed columns
 text, rows, photos  └─ decision model ── yes or no, picks, rates ─────┘    you can filter, sort and join
                                          and checks what the chat model wrote
```

A chat model is good with words, but it can make things up. A decision model writes nothing: it answers a closed question
and says how sure it is. typed_ai uses each for what it does well.

## All functions

Every function takes the row first, then what you ask. A plain name returns the value, `_sure` adds how sure the AI is,
and `_agreed` reads more than once. Functions marked * are new in 0.3.0.

| Fill and write (chat model) | You get |
| --- | --- |
| [`typed_fill(input, task, fields)`](#1-turn-letters-into-columns) * | a `STRUCT` of the columns and types you name |
| [`typed_fill_sure(input, task, fields)`](#1-turn-letters-into-columns) * | `STRUCT(value, sure)`: the same, each field checked by the decision model |
| [`typed_fill_agreed(input, task, fields)`](#2-read-a-long-page-twice) * | `STRUCT(value, agreed, readings)`: read again until two readings match |
| [`typed_text(input, task)`](#3-write-back) * | `VARCHAR`: the text it writes |

| Decide (decision model) | You get |
| --- | --- |
| [`typed_is(input, statement [, cutoff])`](#4-sort-and-decide) | `BOOLEAN`, for `WHERE`; the cutoff is 0.5 unless given |
| [`typed_prob(input, statement)`](#4-sort-and-decide) | `DOUBLE`: how likely, 0 to 1 |
| [`typed_pick(input, question, options)`](#4-sort-and-decide) | `VARCHAR`: one of your options, from a list, a table or pictures |
| [`typed_pick_sure(input, question, options)`](#4-sort-and-decide) * | `STRUCT(value, sure, odds)` |
| [`typed_score(input, question, levels)`](#4-sort-and-decide) | `DOUBLE`: a rating, 0 for the first level |
| [`typed_ask(input, question_json)`](#4-sort-and-decide) | `JSON`: the full answer with odds, confidence and model; takes [up to 50 questions at once](#ask-many-things-at-once) |
| [`typed_box(photo, target)`](#5-match-letters-to-photos) | `STRUCT`: where it is in a photo (Jev only) |

| Test and watch | You get |
| --- | --- |
| [`typed_compare(table, wordings)`](#6-find-the-best-wording) * | right and wrong counts for each wording of a question |
| [`typed_log()`](#7-see-what-happened) * | one row per request: which AI, time, cost, full error |
| [`typed_usage()`](#7-see-what-happened) | one row: spend, budget, requests |
| [`typed_providers()`](#choose-your-ai) | one row per provider: what it can do, limits, price |

## One day at the desk

The three letters from the first example go through every function. Follow along: it cost about half a cent. Every output
is from a real run in December 2026, and answers can differ a little between runs.

### 1. Turn letters into columns

**Use it when** the facts you need are buried in text: emails, notes, reviews, invoices. You name the columns, and each
row gives you typed values you can join and count.

A field is a DuckDB type in quotes, or a list of allowed values:

```sql
SELECT owner, unnest(typed_fill(note, 'read the letter',
  {item: 'VARCHAR', lost_on: 'DATE', place: ['train', 'cafe', 'waiting room', 'other']})) FROM letters;
```

| owner | item | lost_on | place |
| --- | --- | --- | --- |
| Priya | grey rucksack | 2026-03-03 | train |
| Tom | Black leather wallet | 2026-03-02 | cafe |
| Mei | blue teddy bear | **2024-04-26** | waiting room |

Mei only wrote "yesterday". In some runs the chat model leaves her date empty; in this one it made one up.
`typed_fill_sure` has the decision model check each field:

```sql
SELECT owner, r.value.lost_on, round(r.sure.lost_on, 2) AS sure
FROM (SELECT owner, typed_fill_sure(note, 'read the letter', {item: 'VARCHAR', lost_on: 'DATE'}) AS r FROM letters);
```

| owner | lost_on | sure |
| --- | --- | --- |
| Priya | 2026-03-03 | 0.95 |
| Tom | 2026-03-02 | 0.92 |
| Mei | 2024-04-25 | **0.11** |

An answer that does not fit the types stops the query. `SET typed_on_stop = 'null'` leaves that row empty and carries on.

### 2. Read a long page twice

**Use it when** a missing line costs you: price lists, delivery notes, stock counts, scanned forms.

On a long page a chat model can leave lines out without a word. `typed_fill_agreed` reads again until two readings match,
three at most. Name a second AI, and only a match between the two counts.

```sql
CREATE SECRET reader2 (TYPE typed_ai, PROVIDER 'openai', MODEL 'gemini-3.5-flash-lite', API_KEY 'your Google key',
  URL 'https://generativelanguage.googleapis.com/v1beta/openai/chat/completions',
  USD_PER_MTOK_IN 0.30, USD_PER_MTOK_OUT 2.50);   -- check your model's price
SET typed_second_profile = 'reader2';

CREATE TABLE logbook AS SELECT 'Mon 2 March 2026: black wallet, cafe. Blue umbrella, platform 1. Tue 3 March 2026: '
  || 'teddy bear, waiting room. Wristwatch, platform 4. Glasses, main hall.' AS page;

SELECT r.agreed, r.readings, unnest(r.value.lines, recursive := true)
FROM (SELECT typed_fill_agreed(page, 'list every item in the logbook',
                               {lines: 'STRUCT(item VARCHAR, found_on DATE)[]'}) AS r FROM logbook);
```

| agreed | readings | item | found_on |
| --- | --- | --- | --- |
| true | 2 | black wallet | 2026-03-02 |
| true | 2 | Blue umbrella | 2026-03-02 |
| true | 2 | teddy bear | 2026-03-03 |
| true | 2 | Wristwatch | 2026-03-03 |
| true | 2 | Glasses | 2026-03-03 |

When nothing matches, `agreed` is false and `value` is the fullest reading: look at those rows yourself.

<details>
<summary>How well do the checks work? Our tests on real receipts</summary>

- We tested `sure` on 193 photos of real shop receipts ([CORD](https://huggingface.co/datasets/naver-clova-ix/cord-v2),
  CC BY 4.0). `gpt-4.1-mini` read each total and got 6 wrong. Then we checked a wrong total for every receipt. With a
  cut-off of 0.5:

  | Checked by | Planted wrong totals caught | Real mistakes caught | Right totals doubted |
  |---|---|---|---|
  | `jev` | 193 of 193 | 5 of 6 | 2 of 187 |
  | `gemini` | 193 of 193 | 5 of 6 | 1 of 187 |
  | `openai_decisions` | 159 of 193 | 2 of 6 | 7 of 187 |

  Use `jev` or `gemini` to check photos. Each gives its own range of numbers: a right total got about 0.96 from Jev and
  0.86 from Google. Test the cut-off on your own rows.
- `sure` is about the values that came back. It cannot see a line the model left out. A field that came back `NULL` is
  not checked.
- We tested `agreed` on 31 pages of six receipts each, 420 prices in all:

  | Second reading by | Pages agreed | Of those, exactly right | Of those, a price missing or wrong | Pages left for you |
  |---|---|---|---|---|
  | the same AI (`gpt-4.1-mini`) | 27 | 12 | 12 | 4 |
  | another AI (`gemini-3.5-flash-lite`) | 7 | 6 | 0 | 24 |

  The other pages that agreed list a price too many. With two AIs, 6 of the 24 pages left over were exactly right too.
  Use two AIs when a wrong value costs more than a look at the page. They can still share a mistake.
- Two readings agree when numbers, dates and choices are the same. The order of a list does not matter. Text may differ
  in case (A to Z), spaces and punctuation other than `+` and `#`. Text with a digit in it must have the same punctuation.
- `typed_fill_sure` asks two questions per filled field. With Jev they share one request; other providers get the row or
  photo with each question. `typed_fill_agreed` costs two or three readings; a dry run prices three.
- The second AI is never the backup for the first one, also when `typed_fallback` names it.
- A long list needs more than the default 500 tokens: `SET GLOBAL typed_max_output_tokens = 6000`.

</details>

### 3. Write back

**Use it when** each row needs its own words: a reply, a one-line summary, a title, a translation. The answer is plain text.

```sql
SELECT owner, typed_text(note, 'write one short, kind sentence to the owner: we found it, come to the front desk') AS reply
FROM letters WHERE owner IN ('Tom', 'Mei');
-- Tom   We found your black leather wallet; please come to the front desk to pick it up.
-- Mei   We found your daughter's blue teddy bear in the waiting room; please come to the front desk to pick it up.
```

### 4. Sort and decide

**Use it when** a rule is easy to say and hard to write in SQL: is this urgent, which team, how upset. The answer is always
one of the values you allow, with the odds behind it.

| Question | Function |
| --- | --- |
| Keep this row? | `typed_is` in `WHERE` |
| Which rows first? | `typed_prob` in `ORDER BY` |
| Which group? | `typed_pick`, or `typed_pick_sure` to find the close calls |
| How much? | `typed_score` |

```sql
SELECT owner, typed_pick(note, 'what was lost?', ['bag', 'wallet', 'toy', 'phone']) AS lost FROM letters;
-- Priya bag   Tom wallet   Mei toy
-- Options can come from a table: typed_pick(note, 'which shelf?', (SELECT list(name) FROM shelves))

-- The whole row goes in, so the model sees every column
SELECT owner FROM letters l WHERE typed_is(l, 'it was lost on a train');
-- Priya

SELECT owner, round(typed_score(note, 'how upset is the owner?', ['calm', 'worried', 'desperate']), 1) AS upset FROM letters;
-- Priya 1.7   Tom 0.0   Mei 1.1

-- Send only the doubtful ones to a person
SELECT owner, r.value AS desk, r.sure
FROM (SELECT owner, typed_pick_sure(note, 'who should answer this?', ['front desk', 'train crew', 'police']) AS r FROM letters)
WHERE r.sure < 0.9;
-- Tom   front desk   0.69
```

`typed_ask` returns everything the model said, and lets you explain what an option means:

```sql
SELECT typed_ask(note, '{"v": 1, "type": "pick", "question": "how soon should we reply?",
                         "options": ["now", "today", "this week"],
                         "criteria": {"now": "someone is about to travel or is in danger"}}')
FROM letters WHERE owner = 'Priya';
-- {"type":"pick","choice":"now","probabilities":{"now":0.99,"today":0.01,"this week":0.0},"confidence":0.98,
--  "confidence_means":"spread","model":"jev-1.14.0","calibrated":true,"error":null}
```

#### Ask many things at once

**Use it when** you have a list of questions for each row, like a form to fill in. Give each question a name, up to 50,
and take the answers out by name:

```sql
INSTALL json; LOAD json;   -- for ->>
SET VARIABLE form = '{"v": 1, "questions": {
  "soon":  {"type": "yes_no", "question": "the owner needs this back soon"},
  "child": {"type": "yes_no", "question": "it belongs to a child"},
  "money": {"type": "yes_no", "question": "the writer asks for money"},
  "lost":  {"type": "pick",   "question": "what was lost?", "options": ["bag", "wallet", "toy", "phone"]}}}';

SELECT owner, a->'soon'->>'probability' AS soon, a->'child'->>'probability' AS child,
       a->'money'->>'probability' AS money, a->'lost'->>'choice' AS lost
FROM (SELECT owner, typed_ask(note, getvariable('form')) AS a FROM letters);
```

| owner | soon | child | money | lost |
| --- | --- | --- | --- | --- |
| Priya | 0.96 | 0.06 | 0.02 | bag |
| Tom | 0.12 | 0.06 | 0.03 | wallet |
| Mei | 0.9 | 0.98 | 0.02 | toy |

With Jev you pay for each letter once, not once per question. In our test, 240 questions about 10 price tables cost $0.0006
asked 24 at a time and $0.0101 asked one by one, and no odds moved by more than 0.01.

<details>
<summary>Rules for asking many things</summary>

- Each answer has its own `error`. With `typed_on_stop` set to `'row'` or `'null'`, a question that fails has an `error` and
  no odds, and the others still answer.
- If the questions are too much for one request, each is asked alone.
- Each question counts as a row towards `typed_max_rows`.
- Other providers get one request per question, so asking together saves nothing there.
- `typed_prob`, `typed_pick` and `typed_compare` share a Jev request too, when they ask different questions about equal rows
  that are next to each other, as after a join of pages and questions. Two functions in one `SELECT` do not share.

</details>

### 5. Match letters to photos

**Use it when** the row is a picture: sort product photos, check that a label fits, find a part, read a receipt.

A PNG or JPEG in a `BLOB` is sent as a picture, so `read_blob` turns a folder of photos into rows. These four are in
[`docs/found`](docs/found):

| tray_1 | tray_2 | tray_3 | tray_4 |
| --- | --- | --- | --- |
| <img src="docs/found/tray_1.jpg" height="150" alt="black wallet"> | <img src="docs/found/tray_2.jpg" height="150" alt="blue teddy bear in a yellow shirt"> | <img src="docs/found/tray_3.jpg" height="150" alt="silver wristwatch with a black strap"> | <img src="docs/found/tray_4.jpg" height="150" alt="black glasses"> |

```sql
CREATE TABLE found AS SELECT parse_filename(filename, true) AS tray, content FROM read_blob('docs/found/*.jpg');

-- The photos are the options: which one shows what each owner lost? (picture options: Jev only)
SELECT owner, typed_pick(note, 'which photo shows the lost item?',
         (SELECT map_concat(map(list(tray), list(content)), MAP {'not found yet': NULL::BLOB}) FROM found)) AS tray
FROM letters;
-- Priya   not found yet
-- Tom     tray_1
-- Mei     tray_2

-- Fill columns from a photo
SELECT tray, unnest(typed_fill(content, 'describe the item in the photo', {item: 'VARCHAR', color: 'VARCHAR'})) FROM found;
-- tray_1   wallet       black
-- tray_2   teddy bear   blue
-- tray_3   wristwatch   silver and black
-- tray_4   eyeglasses   black

-- Photo and text together: which photo fits this label?
SELECT tray, typed_prob({photo: content, label: 'silver watch, black strap'}, 'the label correctly describes the photo') AS fits
FROM found ORDER BY fits DESC LIMIT 1;
-- tray_3   0.92

-- Where is it? Edges are fractions of the photo's width and height (Jev only)
SELECT typed_box(content, 'the watch face') FROM found WHERE tray = 'tray_3';
-- {'left': 0.35, 'top': 0.25, 'right': 0.67, 'bottom': 0.81, 'confidence': 0.63}
```

<details>
<summary>Photo limits and cost</summary>

- Each side must be 280 to 1568 pixels and each file at most 16 MB; one row's photos together, including option
  pictures, at most 23 MB. Jev refuses other sizes, so typed_ai checks first and sends nothing for those rows. To
  shrink a folder: `magick mogrify -resize '1568x1568>' *.jpg` (it overwrites the files, so work on copies; a side under 280 pixels needs a larger original). For
  PNG files use `*.png`.
- A photo costs about one input token per 380 pixels: a 1024 x 768 photo is about $0.0001 with Jev. Option
  pictures go with every row, so four of them make each row about five times the price. Dry runs and the
  budget count every photo; the row cap counts rows.
- A row with photos goes in its own request.
- Jev calls its photo support a preview: format, limits and accuracy can change. The size limits above are Jev's.
- Picking among several pictures is more reliable than asking yes or no about one.
- `typed_box` always returns a box, even for something that is not there. Ask `typed_is(content, 'there is a watch')` first.
- Jev, Google and OpenAI decisions judge photos. `typed_text` and `typed_fill` read them when the chat model can. For
  `typed_fill_sure` both models must read photos.

</details>

### 6. Find the best wording

**Use it when** answers are nearly right, or before you spend money on a big table.

Small changes in a question change the answers. Make a table with the columns `input` and `answer`, where you know what
is right, and try several wordings:

```sql
CREATE TABLE tests AS FROM (VALUES ('insulin pen', true), ('half-eaten sandwich', false), ('house keys', true),
  ('old newspaper', false), ('passport', true), ('single sock', false), ('inhaler', true), ('empty bottle', false))
  t(input, answer);

FROM typed_compare(tests, ['the owner needs this back today', 'urgent', 'losing this causes real trouble within a day']);
```

| wording | n_asked | n_right | n_wrong | n_unsure | n_unanswered |
| --- | --- | --- | --- | --- | --- |
| losing this causes real trouble within a day | 8 | 8 | 0 | 0 | 0 |
| the owner needs this back today | 8 | 7 | 0 | 1 | 0 |
| urgent | 8 | 5 | 2 | 1 | 0 |

For a pick, add `options := ['tools', 'food', 'other']`. An answer below `sure_at := 0.6` counts as unsure.

To check whether a text says something, put that in the statement. A bare sentence can be judged on whether it is true in
general:

```sql
SELECT typed_is(page, 'The page states: ' || sentence) FROM claims;
```

A user of typed_ai measured this with Jev on 527 pairs of web page text and a sentence: the bare sentence got 475 right,
this wording 519.

### 7. See what happened

**Use it when** you want to know what a job cost, why a row has no answer, or how to keep going when a service is down.

```sql
SELECT requests, printf('$%.4f', spent_usd) AS spent FROM typed_usage();
-- 33   $0.0052

-- An AI that is switched off, to show what a backup does
CREATE SECRET down (TYPE typed_ai, PROVIDER 'openai', MODEL 'none', URL 'http://127.0.0.1:9/v1/chat/completions',
  USD_PER_MTOK_IN 0, USD_PER_MTOK_OUT 0);
SET typed_profile = 'down';
SET typed_fallback = 'jev';     -- asked when the first AI refuses a row or cannot be reached
SET typed_max_retries = 0;      -- do not try the dead server again
SET typed_tag = 'morning';      -- your own label on every line of the log
SELECT owner, typed_prob(note, 'the owner is a parent') AS parent FROM letters;
-- Priya 0.34   Tom 0.26   Mei 0.77

SELECT profile, outcome, rows_answered, error FROM typed_log() WHERE tag = 'morning' ORDER BY log_id;
-- down   failed     0   Could not connect to server
-- down   failed     0   Could not connect to server
-- down   failed     0   Could not connect to server
-- down   paused     0   NULL
-- jev    answered   3   NULL

SET typed_profile = 'jev';      -- back to normal
RESET typed_fallback; RESET typed_max_retries; RESET typed_tag;
```

A fallback is off until you set it, because it is one more service that sees your
rows. A wrong key, a bad request or one of your own limits does not go to it. It must be able to do the same job: only
Jev can stand in for `typed_box`.

A longer example, auditing a chatbot's answers and comparing Jev with a free local model:
[walkthrough](docs/walkthrough.md).

## Choose your AI

**In short:** Jev for deciding and checking, a chat model for filling and writing, a local model for private data.

The SQL stays the same. A secret holds the provider, model and key, and `SET typed_profile` picks one.

| `PROVIDER` | $ per million input tokens | Pictures as options |
| --- | --- | --- |
| `jev` | 0.042 | yes |
| `gemini` | 0.10 | no |
| `openai_decisions` | 0.10 | no |
| `openai` | yours to set, 0 for a local model | no |

What each one can do is in the [table at the top](#typed_ai).

```sql
CREATE SECRET google (TYPE typed_ai, PROVIDER 'gemini', API_KEY 'your key');
CREATE SECRET openai (TYPE typed_ai, PROVIDER 'openai_decisions', API_KEY 'your key');
-- Free, on your own computer: install Ollama and run `ollama pull gemma2:2b`
CREATE SECRET local (TYPE typed_ai, PROVIDER 'openai', MODEL 'gemma2:2b',
  URL 'http://localhost:11434/v1/chat/completions', USD_PER_MTOK_IN 0, USD_PER_MTOK_OUT 0);
SET typed_profile = 'google';   -- or 'openai', 'local', 'jev'

-- Google's chat models fill and write through their OpenAI-style URL
CREATE SECRET gemini_chat (TYPE typed_ai, PROVIDER 'openai', MODEL 'gemini-3.5-flash-lite', API_KEY 'your key',
  URL 'https://generativelanguage.googleapis.com/v1beta/openai/chat/completions',
  USD_PER_MTOK_IN 0.30, USD_PER_MTOK_OUT 2.50);   -- check your model's price

FROM typed_providers();   -- what each one can do, its limits and price
```

- In the DuckDB command line, `API_KEY getenv('MY_KEY')` keeps the key out of your history. `getenv()` does not exist in
  Python and other clients. There, Jev needs no secret when the environment variable `TYPESAFE_API_KEY` is set.
- A secret lasts for one session. `CREATE PERSISTENT SECRET` keeps it.
- For work that must not change under you, name a fixed model in the secret, such as `MODEL 'jev-1.16.0'`, which TypeSafe
  promises to keep until December 2028. The default, `jev-latest`, moves to new versions; on 30 December 2026 it was 1.14.
  Both did equally well on 193 receipt photos, each with a right and a wrong total: 381 of 386.
- To use Jev's servers in the United States, add `URL 'https://api.us.typesafe.ai/v1/systemone'` to the secret. It costs
  10% more, and the budget counts that.
- Odds from different AIs are not on the same scale. Choose the cutoff again when you switch.

<details>
<summary>Profile rules, prices and provider differences</summary>

With no `typed_profile` set, the only `typed_ai` secret is used; with none, the built-in `jev` profile; with
several, the first call lists them. The URL lives only in the secret, next to its key, so no setting can send a
stored key to another server. The URL must use `https`; plain `http` is accepted only for `localhost`, `127.0.0.1`
and `[::1]`, matched exactly, so neither a key nor row data crosses a network unencrypted.

| Provider | Default model | Rows per request | Price (per million tokens) |
| --- | --- | --- | --- |
| `jev` | `jev-latest` | up to 50 (`typed_batch_size`, default 10) | $0.042 in, output free |
| `gemini` | `gemini-decision-1` | 1 | $0.10 in, output free |
| `openai_decisions` | `gpt-6-luna` | 1 | $0.10 in, output free |
| `openai` | none, set `MODEL` | 1 | none, set `USD_PER_MTOK_IN` and `USD_PER_MTOK_OUT` (0 for local) |

Google's free tier may use what you send to improve its products, and allows 50,000 input tokens a minute
(about 40 photos); past that, rows fail with HTTP 429. A provider's `confidence` numbers do not mean the
same thing, so `typed_ask` adds `confidence_means`: `spread` (how bunched the odds are, Jev), `chance_correct`
(Google) or `unknown` (OpenAI). A row a provider refuses to judge is NULL or carries `refused: ...`.
The built-in prices are the base rates: a long-input surcharge, if a provider adds one, is not counted against the
budget.

Rows that share a Jev request are read together, so one row may sway another's answer. `SET typed_batch_size = 1`
sends each row alone.

A row refused as too long for the model, for its photo or for its content fails alone: it is NULL or carries its
reason under `typed_on_stop` `'null'` or `'row'`, and the other rows go on. This relies on knowing each service's
reply: Google's reply for a too-long row is not known yet, so there it may stop the query. A refused row is not
saved, so a rerun sends it again. A bad key or a bad request stops the query in every mode.

The `openai` provider asks for a one-character answer (`Y`/`N`, a letter, or a digit) and reads the model's odds
for it. Models or servers that do not return `logprobs`, such as reasoning models, fail with an error.

</details>

## Before you run it on real data

**Price it.** A dry run calls nothing and returns no answers.

```sql
SET typed_dry_run = true;
SET typed_max_rows = 5000;
SELECT count(typed_prob('letter number ' || i, 'the owner needs this back today')) FROM range(5000) r(i);
SELECT printf('$%.2f', dry_run_usd) AS would_cost FROM typed_usage();   -- $0.01
SET typed_dry_run = false;
```

- `dry_run_usd` adds up over every dry run since the extension loaded.
- A `typed_is` in `WHERE` keeps no rows in a dry run, so work behind it is not priced. Price each step by itself.
- Filling and writing are priced at the longest answer allowed, so the real cost is lower.

**Know the limits.** A query may send 1,000 rows (`typed_max_rows`) and the database may spend $1 (`typed_budget_usd`).

- The row limit counts each function: two functions over 600 rows are 1,200. Repeat readings and checks are not counted.
- A query over the row limit fails, sometimes after its first rows were sent and paid for.
- `WHERE typed_is(...) LIMIT 10` can ask about many thousands of rows. DuckDB reads blocks of 2,048 rows on every thread.
  Limit first: `FROM (SELECT * FROM letters LIMIT 10) l WHERE typed_is(l, '...')`.
- Filter cheaply first. In `WHERE created > DATE '2026-09-01' AND typed_is(...)`, DuckDB checks the date first.
- `EXPLAIN` on a call with only fixed values, such as `typed_prob('some text', 'q')`, makes the call.

**Set a time limit.** An app that waits for an answer can stop a slow query:

```sql
SET typed_query_timeout_s = 10;   -- waits and retries included; 0, the default, means no limit
```

A try that is running at the end may take up to a second more. What happens to the rows left over is up to `typed_on_stop`,
below.

**Read very long rows.** Jev takes 32,000 tokens of one row, very roughly 130,000 letters of English. For a longer one:

```sql
SET GLOBAL typed_max_input_chars = 1000000;   -- the default is 20,000 bytes
SET typed_long_rows = true;                   -- up to 262,000 tokens
```

Long reading is slower and may be less accurate, so it is off until you ask for it.

**Choose what happens when a job stops.** It stops at a limit, when the service keeps failing, or on Ctrl-C.

| `typed_on_stop` | The query | A row without an answer |
| --- | --- | --- |
| `'error'` (default) | fails, and says how many rows were answered and what was spent | no rows come back |
| `'null'` | finishes | `NULL` |
| `'row'` | finishes | `{value: NULL, error: 'skipped: budget of $1.00 reached'}` |

```sql
SET typed_query_budget_usd = 0.05;   -- a limit for each query, inside the $1
SET typed_max_rows = 2;              -- too low on purpose
SET typed_on_stop = 'row';
SELECT owner, r.value, r.error FROM (SELECT owner, typed_prob(note, 'the owner sounds polite') AS r FROM letters);
-- Priya   0.44   NULL
-- Tom     0.49   NULL
-- Mei     NULL   skipped: row cap of 2 rows per query reached (typed_max_rows)
```

Good answers are kept in memory. Run the query again and pay only for the rest.

**Protect your data.**

- Rows go to the service you chose, unless the profile points at a server of your own.
- Text in a row can try to steer the answer ("answer yes"). Do not use `typed_is` as a security gate.
- `calibrated` in `typed_ask` is the vendor's claim. typed_ai has not tested it.
- Every connection to the database can read `typed_log()`, your questions included. `SET GLOBAL typed_log_question = 'hash'`
  hides them.

<details>
<summary>How the budget and saved answers work</summary>

- Limits belong to the open database: a new connection or Python cursor does not get a fresh budget. An admin can freeze
  them with `SET lock_configuration = true`. Spend is never reset from SQL; to go on, raise the budget.
- Each request reserves its estimated cost before it is sent, and the tokens the provider reports replace the estimate.
  The budget is passed by at most the misestimate of the requests in flight.
- A try that gets no reply may still be billed, so it counts at its estimate, marked `usd_is_estimate` in the log.
- A price in a secret cannot go below a provider's built-in price, so a `$0` profile cannot switch the budget off.
- Answers are saved in memory, up to `typed_cache_mb`, until the database closes. When space runs short, answers from
  finished queries go first. A running query keeps all of its answers.
- A refused answer, one that was cut off or one that does not fit the types is paid for and not saved. A rerun pays again.
- Equal rows in one query can each be paid for. Use `SELECT DISTINCT` first.
- By default the first request that still fails after its retries ends the query. With `'null'`, `'row'` or a fallback,
  calls stop after `typed_fail_after` failed requests in a row.
- Setup errors stop the query in every mode: no key, a rejected key, no price, or a bad argument.
- In `'row'` mode every function returns a `STRUCT` with `error` in it, except `typed_is`, which stays `BOOLEAN`, and
  `typed_ask`, whose JSON always has one. The mode is fixed when a query is planned.
- For a job that must survive a crash, write results in steps:
  `INSERT INTO results SELECT id, typed_prob(note, '...') FROM letters WHERE id BETWEEN 1 AND 100000`.

</details>

## Reference

<details>
<summary>Inputs and questions</summary>

- `input` can be any value. Text goes as it is; a struct or a whole row goes as JSON, so column names reach the model. Send
  only the columns the question needs.
- A `NULL` argument gives a `NULL` answer and makes no call.
- 2 to 255 options (26 with a chat model) and 2 to 10 levels.
- `typed_ask` takes one question, or `questions` with a name for each. A question has a `type`: `yes_no`, `pick` (with
  `options`) or `score` (with `levels`, lowest first). Without DuckDB's `json` extension loaded, cast the result with
  `::VARCHAR` before comparing it as text.

</details>

<details>
<summary>All settings</summary>

Scope: a database setting is shared by every connection; a session setting is yours alone.

| Setting | Default | Scope | Meaning |
| --- | --- | --- | --- |
| `typed_profile` | empty | session | the secret to use; empty means the only one, or Jev from `TYPESAFE_API_KEY` |
| `typed_text_profile` | empty | session | the secret that fills and writes; empty means `typed_profile` |
| `typed_second_profile` | empty | session | the secret that does the second reading in `typed_fill_agreed` |
| `typed_fallback` | empty | session | backup secrets, in order |
| `typed_on_stop` | `'error'` | session | what a stopped job shows: `'error'`, `'null'` or `'row'` |
| `typed_dry_run` | false | session | price the query, call nothing |
| `typed_query_budget_usd` | 0 (none) | session | most dollars one query may spend, inside `typed_budget_usd` |
| `typed_tag` | empty | session | your label on every `typed_log()` line |
| `typed_budget_usd` | 1.00 | database | most dollars spent since the extension loaded |
| `typed_max_rows` | 1000 | database | most rows one query may send; saved answers are free |
| `typed_max_input_chars` | 20000 | database | longest input, in bytes; longer ones are refused, never cut |
| `typed_max_output_tokens` | 500 | database | longest answer `typed_text` and `typed_fill` may write |
| `typed_cache_mb` | 256 | database | memory for saved answers |
| `typed_batch_size` | 10 | session | rows per request, for Jev; a row's own questions stay together |
| `typed_long_rows` | false | session | let Jev read one row of up to 262,000 tokens |
| `typed_query_timeout_s` | 0 (none) | session | most seconds one query may spend asking, retries included |
| `typed_concurrency` | 4 | database | requests at the same time, up to 64; raise it on a server with many users |
| `typed_timeout_s` | 30 | session | whole seconds per try, 1 to 600; for the whole query set `typed_query_timeout_s` |
| `typed_max_retries` | 3 | session | more tries after 408, 429, 5xx or a dropped connection |
| `typed_fail_after` | 3 | session | failed requests in a row before calls stop; 0 is off |
| `typed_log_rows` | 1000 | database | lines `typed_log()` keeps; 0 turns it off |
| `typed_log_question` | `'full'` | database | the question in the log: `'full'`, `'hash'` or `'off'` |

HTTP goes through DuckDB's `httpfs`, which loads on first use and honours DuckDB's proxy settings. On a server that may
not download extensions, install `httpfs` for the same DuckDB version in the same extension folder first.

</details>

<details>
<summary>Columns of <code>typed_log()</code>, alerts and privacy</summary>

| Column | Meaning |
| --- | --- |
| `log_id` | counts up by one, so `WHERE log_id > 1234` reads what is new; a gap means lines were dropped |
| `outcome` | request: `answered` (at least one row), `refused`, `failed`, `cancelled`; rows never sent: `skipped`, `stopped`, `cancelled`; the service: `paused`, `resumed` |
| `rows`, `rows_answered`, `rows_refused` | one for each question about a row; a refused request is split and asked again, row by row and then question by question, and each refusal then has its own line |
| `first_status`, `http_status`, `attempts` | HTTP status of the first and last try, and how many tries; `typed_usage()` counts a request once |
| `wait_seconds` | waiting for a free slot (`typed_concurrency`), before the first try |
| `seconds`, `last_try_seconds` | all tries with the waits between them, and the last try alone |
| `usd`, `usd_is_estimate` | cost; `NULL` when nothing was sent |
| `backup_of` | the profile that failed these rows before |
| `request_id` | the service's own id, for its support team; Google sends none |
| `error` | the service's reply, up to 10,000 bytes |

- Failed share by service:
  `SELECT profile, avg((outcome = 'failed')::INT) FROM typed_log() WHERE attempts > 0 GROUP BY profile`.
- A failure that ends the query has two lines with the same error: `failed` for the request and `stopped` for the query.
  Count failures by `outcome`, not by `error`.
- typed_ai never logs row text, written answers or keys, but a service may repeat part of a row in its reply. A rejected key's reply is
  not kept, since services repeat part of the key.
- Every connection to the database can read the log and `last_error`. If you build questions from what people type, their words are in the log too. `SET GLOBAL typed_log_question = 'hash'` keeps only
  the question's `md5` (a short or common question can be guessed from it), `'off'` keeps nothing of it, and `SET GLOBAL typed_log_rows = 0` turns the log off.
- The log is lost when the process ends. To keep it, copy new lines into a table of your own.

</details>

<details>
<summary>Build and test</summary>

Needs git, CMake, Ninja, Python and a C++ compiler. The build is for DuckDB v1.5.6, which it compiles too.

```sh
git clone --recurse-submodules https://github.com/hfmsio/duckdb-typed-ai
cd duckdb-typed-ai
GEN=ninja make                         # the first build takes a while
python3 test/mock_server.py 8765 &     # a stand-in for every provider; use another port if 8765 is taken
TYPED_AI_MOCK=http://127.0.0.1:8765 make test
./build/release/duckdb                 # typed_ai is built in; LOAD httpfs happens on first use
```

| Test file | Needs | Cost |
| --- | --- | --- |
| `test/sql/typed_ai.test` | nothing | free |
| `test/sql/typed_ai_mock.test` | `TYPED_AI_MOCK` pointing at `test/mock_server.py` | free |
| `test/sql/typed_ai_live.test` | `TYPED_AI_OLLAMA` and `TYPED_AI_OLLAMA_MODEL`, e.g. `http://localhost:11434` and `gemma2:2b` | free |
| `test/sql/typed_ai_jev.test` | `TYPESAFE_API_KEY` | under $0.001, capped by the test itself |

Other DuckDB builds load the extension file with `duckdb -unsigned` and
`LOAD 'build/release/extension/typed_ai/typed_ai.duckdb_extension'`.

</details>

MIT licence. The photos are CC0, from Wikimedia Commons:
[wallet](https://commons.wikimedia.org/wiki/File:Ko%C5%BEen%C3%A1_pe%C5%88a%C5%BEenka.jpg),
[teddy bear](https://commons.wikimedia.org/wiki/File:Teddy_bear..blue.jpg),
[wristwatch](https://commons.wikimedia.org/wiki/File:Fashion-wristwatch-time-watch_%2824217032812%29.jpg),
[glasses](https://commons.wikimedia.org/wiki/File:Black_Titanium_Frame_Eyeglasses,_JINS_MTF-16S-151B,_1.jpg).
