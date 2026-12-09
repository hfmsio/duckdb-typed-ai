#!/usr/bin/env python3
"""A stand-in for Jev and OpenAI-compatible servers, so tests cost nothing.

Paths:  /jev/v1/systemone              answers like Jev
        /openai/v1/chat/completions    answers like an OpenAI-compatible server with logprobs
        /gemini/v1beta/decisions       answers like Google's Decisions API; "forbidden" in a row blocks it
        /openaid/v1/decisions          answers like OpenAI's Decisions API; "forbidden" in a row is refused
        /<fault>/...                   fails first: fail500, fail429, fail401, fail400, garbage, nologprobs, slow (2 s)
        /count  /reset                 requests seen since the last reset

Answers follow simple rules so tests can predict them: yes/no is 0.9 when the text says "broken", else 0.1;
pick chooses the first option named in the text, or whose picture is in the text, else the first option; score is
the number of "!" (capped); a box is always left 0.25, top 0.1, right 0.75, bottom 0.9.
A photo is judged on its file bytes, so a test photo can carry the word in its header. Photos need Jev's preview
header and every asset must be used, as Jev requires; /photos counts the photos seen.

A row saying "toolong" gets Jev's context error; a photo holding "badphoto" is refused; one holding "nosure" gets a
box with no confidence.

Run: python3 test/mock_server.py [port]   (default 8765)
"""

import base64
import json
import math
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

lock = threading.Lock()
count = 0
photos = 0


def judge(text, kind, options, pictures=None):
    pictures = pictures or {}
    if kind == "pick":
        chosen = next(
            (o for o in options if o.lower() in text.lower() or (pictures.get(o) or "\0") in text), options[0]
        )
    text = text.lower()
    if kind == "yes_no":
        return {"yes": 0.9 if "broken" in text else 0.1}
    if kind == "pick":
        return {o: (0.8 if o == chosen else 0.2 / max(len(options) - 1, 1)) for o in options}
    level = min(text.count("!"), len(options) - 1)
    return {str(i): (1.0 if i == level else 0.0) for i in range(len(options))}


def swap_photos(value, assets):
    """Replaces each photo reference with the photo's bytes as text, as Jev replaces it with the image."""
    if isinstance(value, dict):
        return {k: swap_photos(v, assets) for k, v in value.items()}
    if isinstance(value, list):
        return [swap_photos(v, assets) for v in value]
    if isinstance(value, str) and value in assets:
        return base64.b64decode(assets[value]["data_base64"], validate=True).decode("latin-1")
    return value


def jev_answer(body):
    assets, answers = body.get("assets", {}), {}
    state = swap_photos(body["state"], assets)
    for qid, q in body["questions"].items():
        instructions = q["instructions"]
        # Judge the row only, never the question, so answers depend on the data.
        text = (
            json.dumps(state[instructions["row"].strip("`")]) if isinstance(instructions, dict) else json.dumps(state)
        )
        if q["type"] == "noul":
            answers[qid] = {"type": "noul", "noul": judge(text, "yes_no", [])["yes"]}
        elif q["type"] == "box":
            box = {"left": 0.25, "top": 0.1, "right": 0.75, "bottom": 0.9}
            answers[qid] = {"type": "box", "box": box, "confidence": None if "nosure" in text else 0.8}
        elif q["type"] == "choice":
            # Pictures written the way the judged text writes them, so a photo matches itself.
            pictures = {k: json.dumps(v)[1:-1] for k, v in swap_photos(q["criteria"], assets).items() if v}
            probs = judge(text, "pick", list(q["criteria"].keys()), pictures)
            answers[qid] = {
                "type": "choice",
                "choice": max(probs, key=probs.get),
                "probabilities": probs,
                "confidence": 0.7,
            }
        else:
            probs = judge(text, "score", q["criteria"])
            score = sum(int(k) * p for k, p in probs.items())
            answers[qid] = {"type": "score", "score": score, "probabilities": probs, "confidence": 0.9}
    return {"model": "jev-mock-1.0", "answers": answers, "usage": {"input_tokens": 1000, "output_tokens": 10}}


def openai_answer(body, with_logprobs=True):
    prompt = body["messages"][-1]["content"]
    lines = prompt.split("\n")
    options = [l.split(") ", 1)[1].split(" (")[0] for l in lines if len(l) > 2 and l[1] == ")"]
    labels = [l[0] for l in lines if len(l) > 2 and l[1] == ")"]
    kind = "yes_no" if "Answer Y for yes" in prompt else ("pick" if "letter" in prompt else "score")
    probs = judge(prompt.split("\n\nQuestion:")[0], kind, options)
    if kind == "yes_no":
        top = [("Y", probs["yes"]), ("N", 1 - probs["yes"])]
    else:
        top = [(labels[i], p) for i, p in enumerate(probs.values())]
    top = [{"token": t, "logprob": math.log(max(p, 1e-9))} for t, p in top]
    choice = {"index": 0, "message": {"role": "assistant", "content": top[0]["token"]}}
    if with_logprobs:
        choice["logprobs"] = {
            "content": [{"token": top[0]["token"], "logprob": top[0]["logprob"], "top_logprobs": top}]
        }
    return {"model": "mock-small", "choices": [choice], "usage": {"prompt_tokens": 500, "completion_tokens": 1}}


def photo_text(data):
    return base64.b64decode(data, validate=True).decode("latin-1")


def gemini_answer(body):
    value = body["input"]
    if not isinstance(value, str):
        value = " ".join(b["text"] if b["type"] == "text" else photo_text(b["data"]) for b in value)
    usage = {"total_input_tokens": 300, "total_output_tokens": 0}
    if "forbidden" in value:
        return {"answers": {}, "usage": usage, "prompt_feedback": {"block_reason": "safety"}}
    answers = {}
    for qid, q in body["questions"].items():
        if "described" in q["instructions"]:
            if q["type"] == "noul":
                assert q["criteria"]["true_description"] == "YESDESC"
            else:
                assert q["criteria"] == ["low: LOWDESC", "high"]
        if q["type"] == "noul":
            answers[qid] = {"type": "noul", "noul": judge(value, "yes_no", [])["yes"], "confidence": 0.9}
            continue
        kind = "pick" if q["type"] == "choice" else "score"
        assert all(isinstance(v, str) for v in (q["criteria"].values() if kind == "pick" else q["criteria"]))
        probs = judge(value, kind, list(q["criteria"]))
        answer = {"type": q["type"], "probabilities": probs, "confidence": 0.6}
        if kind == "pick":
            answer["choice"] = max(probs, key=probs.get)
        else:
            answer["score"] = sum(int(k) * p for k, p in probs.items())
        answers[qid] = answer
    return {"answers": answers, "usage": usage}


def openai_decision(body):
    value = body["input"]
    if not isinstance(value, str):
        parts = value[0]["content"]
        value = " ".join(
            p["text"] if p["type"] == "input_text" else photo_text(p["image_url"].split(";base64,")[1]) for p in parts
        )
    answers = []
    for q in body["questions"]:
        name = q["name"]
        if "described" in q["instructions"]:
            assert "Yes means: YESDESC" in q["instructions"]
        if "forbidden" in value:
            answers.append({"type": "refusal", "name": name})
        elif q["type"] == "predicate":
            answers.append({"type": "predicate", "name": name, "probability": judge(value, "yes_no", [])["yes"]})
        elif q["type"] == "choice":
            probs = judge(value, "pick", [c["value"] for c in q["choices"]])
            listed = [{"value": k, "probability": p} for k, p in probs.items()]
            best = max(probs, key=probs.get)
            answers.append({"type": "choice", "name": name, "choice": best, "probabilities": listed, "confidence": 0.5})
        else:
            probs = judge(value, "score", [l["label"] for l in q["levels"]])
            listed = [{"value": int(k), "probability": p} for k, p in probs.items()]
            score = sum(int(k) * p for k, p in probs.items())
            answers.append({"type": "score", "name": name, "score": score, "probabilities": listed, "confidence": 0.5})
    return {"model": "luna-mock", "answers": answers, "usage": {"input_tokens": 200, "output_tokens": 0}}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, payload, headers=None):
        data = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def get_body(self):
        global count, photos
        with lock:
            if self.path.startswith("/reset"):
                count = photos = 0
                return b"ok"
            return str(photos if self.path.startswith("/photos") else count).encode()

    def do_GET(self):
        self.reply(200, self.get_body())

    def do_HEAD(self):
        # read_text() asks for the size first. HEAD on /reset must not reset, so it reports "ok".
        with lock:
            size = (
                2 if self.path.startswith("/reset") else len(str(photos if self.path.startswith("/photos") else count))
            )
        self.send_response(200)
        self.send_header("Content-Length", str(size))
        self.end_headers()

    def do_POST(self):
        global count, photos
        with lock:
            count += 1
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        fault = self.path.split("/")[1]
        if fault == "fail500":
            return self.reply(500, {"error": "boom"})
        if fault == "fail429":
            return self.reply(429, {"error": "slow down"}, {"Retry-After": "0"})
        if fault == "fail401":
            return self.reply(401, {"error": "bad key"})
        if fault == "fail400":
            return self.reply(400, {"error": "bad request"})
        if fault == "slow":
            time.sleep(2)
        if fault == "garbage":
            return self.reply(200, b"not json")
        assets = body.get("assets", {})
        if assets:
            if self.headers.get("TypeSafe-Danger-Zone-Images") != "true":
                return self.reply(400, {"error": "images are not turned on"})
            used = json.dumps([body["state"], body["questions"]])
            if any(ref not in used for ref in assets):
                return self.reply(400, {"error": "an asset is not referenced"})
            with lock:
                photos += len(assets)
        if "toolong" in json.dumps(body.get("state", "")):
            return self.reply(400, {"detail": {"error_type": "max_tokens_exceeded"}})
        if any(b"badphoto" in base64.b64decode(a["data_base64"]) for a in assets.values()):
            return self.reply(400, {"detail": {"error_type": "api_usage_error", "message": "Invalid image request."}})
        if "decisions" in self.path and "badimage" in json.dumps(body):
            # What each service really says about a photo it cannot read
            google = {"message": "Unable to process input image.", "code": "invalid_request"}
            openai = {"message": "Invalid image data.", "type": "invalid_request_error", "code": None}
            return self.reply(400, {"error": google if "v1beta" in self.path else openai})
        if "v1beta/decisions" in self.path:
            if self.headers.get("x-goog-api-key") != "gk":
                return self.reply(400, {"error": {"code": 400, "details": [{"reason": "API_KEY_INVALID"}]}})
            return self.reply(200, gemini_answer(body))
        if "v1/decisions" in self.path:
            if self.headers.get("Authorization") != "Bearer k":
                return self.reply(401, {"error": "bad key"})
            return self.reply(200, openai_decision(body))
        if "chat/completions" in self.path:
            return self.reply(200, openai_answer(body, with_logprobs=fault != "nologprobs"))
        return self.reply(200, jev_answer(body))


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
