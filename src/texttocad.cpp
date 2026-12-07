//-----------------------------------------------------------------------------
// Text to CAD: describe a part in plain English, and have Claude (the AI
// model from Anthropic) turn it into a SolveSpace model.
//
// How it works:
//   1. The description is sent to the Claude API, together with a JSON schema
//      for a simple "part recipe": a list of features, where each feature is
//      a 2d sketch (rectangles, circles, slots, polygons) on one of the three
//      base planes, followed by an extrude, a cut, or a revolve.
//   2. The recipe that comes back is turned into ordinary SolveSpace groups,
//      requests and constraints, exactly as if they had been drawn by hand,
//      so that the result can be edited further with the normal tools.
//
// The HTTP request is made with the `curl` program, which ships with macOS,
// Linux and Windows 10 and later, so that SolveSpace needs no new libraries.
//-----------------------------------------------------------------------------
#include "solvespace.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace SolveSpace {
namespace TextToCad {

//-----------------------------------------------------------------------------
// A small JSON reader and writer; just enough for the API and the recipe.
//-----------------------------------------------------------------------------
struct JsonValue {
    enum class Kind { NUL, BOOL, NUMBER, STRING, ARRAY, OBJECT };
    Kind                                            kind = Kind::NUL;
    bool                                            boolean = false;
    double                                          number = 0.0;
    std::string                                     str;
    std::vector<JsonValue>                          items;
    std::vector<std::pair<std::string, JsonValue>>  members;

    const JsonValue *Get(const std::string &key) const {
        if(kind != Kind::OBJECT) return NULL;
        for(const auto &m : members) {
            if(m.first == key) return &m.second;
        }
        return NULL;
    }
    bool IsNumber() const { return kind == Kind::NUMBER; }
    bool IsString() const { return kind == Kind::STRING; }
    bool IsArray()  const { return kind == Kind::ARRAY;  }
    bool IsObject() const { return kind == Kind::OBJECT; }
};

class JsonParser {
public:
    const std::string &s;
    size_t             pos = 0;
    std::string        error;

    JsonParser(const std::string &text) : s(text) {}

    void SkipSpace() {
        while(pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' ||
                                 s[pos] == '\n' || s[pos] == '\r')) {
            pos++;
        }
    }

    bool Fail(const std::string &msg) {
        if(error.empty()) error = ssprintf("%s (at character %d)", msg.c_str(), (int)pos);
        return false;
    }

    static void AppendUtf8(std::string *out, uint32_t cp) {
        if(cp < 0x80) {
            *out += (char)cp;
        } else if(cp < 0x800) {
            *out += (char)(0xC0 | (cp >> 6));
            *out += (char)(0x80 | (cp & 0x3F));
        } else if(cp < 0x10000) {
            *out += (char)(0xE0 | (cp >> 12));
            *out += (char)(0x80 | ((cp >> 6) & 0x3F));
            *out += (char)(0x80 | (cp & 0x3F));
        } else {
            *out += (char)(0xF0 | (cp >> 18));
            *out += (char)(0x80 | ((cp >> 12) & 0x3F));
            *out += (char)(0x80 | ((cp >> 6) & 0x3F));
            *out += (char)(0x80 | (cp & 0x3F));
        }
    }

    bool ParseHex4(uint32_t *out) {
        if(pos + 4 > s.size()) return Fail("bad \\u escape");
        uint32_t v = 0;
        for(int i = 0; i < 4; i++) {
            char c = s[pos++];
            v <<= 4;
            if(c >= '0' && c <= '9')      v |= (uint32_t)(c - '0');
            else if(c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if(c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else return Fail("bad \\u escape");
        }
        *out = v;
        return true;
    }

    bool ParseString(std::string *out) {
        if(pos >= s.size() || s[pos] != '"') return Fail("expected a string");
        pos++;
        while(pos < s.size()) {
            char c = s[pos++];
            if(c == '"') return true;
            if(c != '\\') {
                *out += c;
                continue;
            }
            if(pos >= s.size()) break;
            char e = s[pos++];
            switch(e) {
                case '"':  *out += '"';  break;
                case '\\': *out += '\\'; break;
                case '/':  *out += '/';  break;
                case 'b':  *out += '\b'; break;
                case 'f':  *out += '\f'; break;
                case 'n':  *out += '\n'; break;
                case 'r':  *out += '\r'; break;
                case 't':  *out += '\t'; break;
                case 'u': {
                    uint32_t cp;
                    if(!ParseHex4(&cp)) return false;
                    if(cp >= 0xD800 && cp < 0xDC00 && pos + 6 <= s.size() &&
                       s[pos] == '\\' && s[pos + 1] == 'u') {
                        pos += 2;
                        uint32_t lo;
                        if(!ParseHex4(&lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return Fail("bad escape in string");
            }
        }
        return Fail("unterminated string");
    }

    bool ParseValue(JsonValue *v, int depth = 0) {
        if(depth > 64) return Fail("JSON nested too deeply");
        SkipSpace();
        if(pos >= s.size()) return Fail("unexpected end of JSON");
        char c = s[pos];
        if(c == '{') {
            v->kind = JsonValue::Kind::OBJECT;
            pos++;
            SkipSpace();
            if(pos < s.size() && s[pos] == '}') { pos++; return true; }
            while(true) {
                SkipSpace();
                std::string key;
                if(!ParseString(&key)) return false;
                SkipSpace();
                if(pos >= s.size() || s[pos] != ':') return Fail("expected ':'");
                pos++;
                JsonValue member;
                if(!ParseValue(&member, depth + 1)) return false;
                v->members.emplace_back(key, std::move(member));
                SkipSpace();
                if(pos < s.size() && s[pos] == ',') { pos++; continue; }
                if(pos < s.size() && s[pos] == '}') { pos++; return true; }
                return Fail("expected ',' or '}'");
            }
        } else if(c == '[') {
            v->kind = JsonValue::Kind::ARRAY;
            pos++;
            SkipSpace();
            if(pos < s.size() && s[pos] == ']') { pos++; return true; }
            while(true) {
                JsonValue item;
                if(!ParseValue(&item, depth + 1)) return false;
                v->items.push_back(std::move(item));
                SkipSpace();
                if(pos < s.size() && s[pos] == ',') { pos++; continue; }
                if(pos < s.size() && s[pos] == ']') { pos++; return true; }
                return Fail("expected ',' or ']'");
            }
        } else if(c == '"') {
            v->kind = JsonValue::Kind::STRING;
            return ParseString(&v->str);
        } else if(s.compare(pos, 4, "true") == 0) {
            v->kind = JsonValue::Kind::BOOL; v->boolean = true;  pos += 4; return true;
        } else if(s.compare(pos, 5, "false") == 0) {
            v->kind = JsonValue::Kind::BOOL; v->boolean = false; pos += 5; return true;
        } else if(s.compare(pos, 4, "null") == 0) {
            v->kind = JsonValue::Kind::NUL; pos += 4; return true;
        } else if(c == '-' || (c >= '0' && c <= '9')) {
            size_t start = pos;
            pos++;
            while(pos < s.size() && (isdigit((unsigned char)s[pos]) || s[pos] == '.' ||
                                     s[pos] == 'e' || s[pos] == 'E' ||
                                     s[pos] == '+' || s[pos] == '-')) {
                pos++;
            }
            v->kind = JsonValue::Kind::NUMBER;
            // strtod depends on the locale's decimal separator, so parse by hand-ish:
            // use the C locale through a stream.
            std::istringstream ss(s.substr(start, pos - start));
            ss.imbue(std::locale::classic());
            ss >> v->number;
            if(ss.fail()) return Fail("bad number");
            return true;
        }
        return Fail("unexpected character in JSON");
    }

    static bool Parse(const std::string &text, JsonValue *out, std::string *err) {
        JsonParser p(text);
        if(!p.ParseValue(out)) {
            *err = p.error;
            return false;
        }
        p.SkipSpace();
        if(p.pos != text.size()) {
            p.Fail("extra text after JSON");
            *err = p.error;
            return false;
        }
        return true;
    }
};

static std::string JsonQuote(const std::string &in) {
    std::string out = "\"";
    for(unsigned char c : in) {
        switch(c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if(c < 0x20) {
                    out += ssprintf("\\u%04x", c);
                } else {
                    out += (char)c;
                }
        }
    }
    out += "\"";
    return out;
}

//-----------------------------------------------------------------------------
// What we tell Claude, and the shape of the answer we want back.
//-----------------------------------------------------------------------------
static const char *MODEL = "claude-opus-5-5";

static const char *SYSTEM_PROMPT = R"(You are the "Text to CAD" assistant built into SolveSpace, a parametric 3D CAD program used in a small machine shop. A machinist types a plain-English description of a part. You answer with a part recipe (JSON, matching the given schema) that SolveSpace turns into a solid model.

How the recipe is built:
- The part is built from "features", in order. Each feature is one 2D sketch followed by one operation.
- Every sketch lies on one of three base planes, shifted along that plane's normal by "offset":
    plane "XY": sketch coordinates (x, y) become 3D point (x, y, offset).  Normal is +Z.
    plane "YZ": sketch coordinates (x, y) become 3D point (offset, x, y).  Normal is +X.
    plane "ZX": sketch coordinates (x, y) become 3D point (y, offset, x).  Normal is +Y.
- Operations:
    "extrude": adds material. The closed shapes in the sketch are pushed along the plane normal by "depth" (negative depth goes the other way). If "both_sides" is true, the extrusion is centered on the sketch plane with total length |depth|.
    "cut": removes material, the same way as extrude.
    "revolve": adds material by spinning the closed shapes 360 degrees around the sketch's own x axis ("axis": "x") or y axis ("axis": "y"), which pass through the sketch origin. Use this for turned (lathe) parts: draw half of the cross section on one side of the axis as a polygon, touching or above the axis, never crossing it.
    "revolve_cut": removes material the same way as revolve (grooves, internal bores on turned parts).
  For revolve and revolve_cut, "depth" and "both_sides" are ignored (send 0 and false); for extrude and cut, "axis" is ignored (send "x").
- Shapes (all coordinates in the sketch's own x, y, in the recipe's units):
    "rectangle": lower-left corner (x, y), width, height, and corner_radius (0 for sharp corners).
    "circle": center (cx, cy) and diameter. Use for holes, bosses, round stock.
    "slot": an obround slot with rounded ends; the centers of the two end arcs are (x1, y1) and (x2, y2), and width is the slot width (= end diameter).
    "polygon": a closed outline through the listed points, in order (at least 3 points, no repeated last point, edges must not cross). Use for chamfers, L-shapes, hexagons, turned-part profiles, etc. Compute regular polygon vertices exactly.
- Shapes in one feature must not overlap each other, except that a shape fully inside another makes a hole in it (like a washer: big circle with a smaller circle inside, then extrude).
- Every operation after the first works on the solid built so far. The first feature must be "extrude" or "revolve".

Conventions:
- Use the units the person uses. If they give no units, assume inches (US machine shop). Fractions like 1/4" mean 0.25.
- Put the part in a sensible place: for plates and blocks, sit the part on the XY plane with its lower-left corner at the origin and thickness going up in +Z, unless the description implies something else. For turned parts (shafts, pins, bushings, spacers), revolve a profile drawn on the XY plane around its x axis, so the part's axis lies along X.
- Through holes and through cuts: make them go all the way through with a little extra on each side so no thin skin is left, e.g. for a 0.25 thick plate, sketch the holes on plane XY at offset -0.05 and cut with depth 0.35.
- Pockets and counterbores: sketch at the face where the cut starts and cut into the material (for example offset = top-face height, negative depth to go down).
- Standard holes: if a tap or clearance hole is described by a screw size (like "1/4-20 tapped" or "clearance for #10"), use the standard drill size for the hole diameter and mention it in the notes. Threads are not modeled.
- Keep it simple and exact. Use the fewest features that make the part correct.
- Give every feature a short, plain name like "base plate", "bolt holes", "center bore".
- Put the assumptions you made in "notes" (one to four short sentences, plain language, no markdown). If the description is not a part at all, or is too unclear to model, return an empty "features" list and explain in "notes" what is missing.
)";

static const char *RECIPE_SCHEMA = R"({
  "type": "object",
  "additionalProperties": false,
  "required": ["part_name", "units", "notes", "features"],
  "properties": {
    "part_name": {"type": "string"},
    "units": {"type": "string", "enum": ["inch", "mm"]},
    "notes": {"type": "string"},
    "features": {
      "type": "array",
      "items": {
        "type": "object",
        "additionalProperties": false,
        "required": ["name", "plane", "offset", "operation", "depth", "both_sides", "axis", "shapes"],
        "properties": {
          "name": {"type": "string"},
          "plane": {"type": "string", "enum": ["XY", "YZ", "ZX"]},
          "offset": {"type": "number"},
          "operation": {"type": "string", "enum": ["extrude", "cut", "revolve", "revolve_cut"]},
          "depth": {"type": "number"},
          "both_sides": {"type": "boolean"},
          "axis": {"type": "string", "enum": ["x", "y"]},
          "shapes": {
            "type": "array",
            "items": {
              "anyOf": [
                {
                  "type": "object",
                  "additionalProperties": false,
                  "required": ["type", "x", "y", "width", "height", "corner_radius"],
                  "properties": {
                    "type": {"type": "string", "const": "rectangle"},
                    "x": {"type": "number"},
                    "y": {"type": "number"},
                    "width": {"type": "number"},
                    "height": {"type": "number"},
                    "corner_radius": {"type": "number"}
                  }
                },
                {
                  "type": "object",
                  "additionalProperties": false,
                  "required": ["type", "cx", "cy", "diameter"],
                  "properties": {
                    "type": {"type": "string", "const": "circle"},
                    "cx": {"type": "number"},
                    "cy": {"type": "number"},
                    "diameter": {"type": "number"}
                  }
                },
                {
                  "type": "object",
                  "additionalProperties": false,
                  "required": ["type", "x1", "y1", "x2", "y2", "width"],
                  "properties": {
                    "type": {"type": "string", "const": "slot"},
                    "x1": {"type": "number"},
                    "y1": {"type": "number"},
                    "x2": {"type": "number"},
                    "y2": {"type": "number"},
                    "width": {"type": "number"}
                  }
                },
                {
                  "type": "object",
                  "additionalProperties": false,
                  "required": ["type", "points"],
                  "properties": {
                    "type": {"type": "string", "const": "polygon"},
                    "points": {
                      "type": "array",
                      "items": {
                        "type": "object",
                        "additionalProperties": false,
                        "required": ["x", "y"],
                        "properties": {
                          "x": {"type": "number"},
                          "y": {"type": "number"}
                        }
                      }
                    }
                  }
                }
              ]
            }
          }
        }
      }
    }
  }
})";

std::string BuildApiRequestBody(const std::string &description) {
    std::string body;
    body += "{\"model\":" + JsonQuote(MODEL);
    body += ",\"max_tokens\":16000";
    body += ",\"system\":" + JsonQuote(SYSTEM_PROMPT);
    body += ",\"messages\":[{\"role\":\"user\",\"content\":" + JsonQuote(description) + "}]";
    body += ",\"output_config\":{\"effort\":\"medium\",\"format\":{\"type\":\"json_schema\","
            "\"schema\":" + std::string(RECIPE_SCHEMA) + "}}";
    body += ",\"fallbacks\":\"default\"";
    body += "}";
    return body;
}

//-----------------------------------------------------------------------------
// Turning the API's answer into a recipe.
//-----------------------------------------------------------------------------
bool ParseApiResponse(const std::string &httpBody, int httpStatus,
                      std::string *recipeJson, std::string *error) {
    JsonValue resp;
    std::string perr;
    if(!JsonParser::Parse(httpBody, &resp, &perr)) {
        *error = ssprintf("Got an answer from the server that could not be read "
                          "(HTTP status %d).", httpStatus);
        return false;
    }

    if(const JsonValue *err = resp.Get("error")) {
        std::string msg;
        if(const JsonValue *m = err->Get("message")) msg = m->str;
        std::string type;
        if(const JsonValue *t = err->Get("type")) type = t->str;
        if(httpStatus == 401 || type == "authentication_error") {
            *error = "The Claude API key was not accepted. Check the key "
                     "(it starts with sk-ant-) and set it again.";
        } else if(httpStatus == 429 || type == "rate_limit_error") {
            *error = "Too many requests right now. Wait a minute and try again.";
        } else if(httpStatus == 529 || type == "overloaded_error") {
            *error = "Claude is busy right now. Wait a minute and try again.";
        } else if(type == "billing_error" || msg.find("credit") != std::string::npos) {
            *error = "The Claude account has no credit left. Add credit at "
                     "platform.claude.com and try again.";
        } else {
            *error = "The Claude API returned an error: " + msg;
        }
        return false;
    }
    if(httpStatus < 200 || httpStatus >= 300) {
        *error = ssprintf("The Claude API returned HTTP status %d.", httpStatus);
        return false;
    }

    std::string stopReason;
    if(const JsonValue *sr = resp.Get("stop_reason")) stopReason = sr->str;
    if(stopReason == "refusal") {
        *error = "Claude declined to make this part. Try describing it differently.";
        return false;
    }
    if(stopReason == "max_tokens") {
        *error = "The answer was too long and got cut off. Try a simpler "
                 "description, or build the part in steps.";
        return false;
    }

    const JsonValue *content = resp.Get("content");
    if(!content || !content->IsArray()) {
        *error = "The answer from Claude had no content.";
        return false;
    }
    const JsonValue *lastText = NULL;
    for(const JsonValue &block : content->items) {
        const JsonValue *type = block.Get("type");
        if(type && type->str == "text") lastText = &block;
    }
    if(!lastText || !lastText->Get("text")) {
        *error = "The answer from Claude had no text in it.";
        return false;
    }
    *recipeJson = lastText->Get("text")->str;
    return true;
}

//-----------------------------------------------------------------------------
// Calling the API through the curl program.
//-----------------------------------------------------------------------------
static std::string TempDirectory() {
#if defined(_WIN32)
    const char *vars[] = { "TEMP", "TMP" };
#else
    const char *vars[] = { "TMPDIR", "TMP" };
#endif
    for(const char *v : vars) {
        const char *d = getenv(v);
        if(d && *d) {
            std::string dir = d;
            if(dir.back() == '/' || dir.back() == '\\') dir.pop_back();
            return dir;
        }
    }
#if defined(_WIN32)
    return ".";
#else
    return "/tmp";
#endif
}

static bool WriteWholeFile(const std::string &path, const std::string &data) {
    FILE *f = fopen(path.c_str(), "wb");
    if(!f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

static std::string ReadWholeFile(const std::string &path) {
    std::string data;
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return data;
    char buf[4096];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    return data;
}

std::string GetApiKey() {
    std::string key = Platform::GetSettings()->ThawString("TextToCad_ApiKey", "");
    if(key.empty()) {
        const char *env = getenv("ANTHROPIC_API_KEY");
        if(env) key = env;
    }
    return key;
}

void SetApiKey(const std::string &key) {
    std::string k = key;
    // Trim spaces and quotes that sneak in when pasting.
    while(!k.empty() && (isspace((unsigned char)k.back()) || k.back() == '"')) k.pop_back();
    while(!k.empty() && (isspace((unsigned char)k[0]) || k[0] == '"')) k.erase(0, 1);
    Platform::GetSettings()->FreezeString("TextToCad_ApiKey", k);
}

bool AskClaude(const std::string &apiKey, const std::string &description,
               std::string *recipeJson, std::string *error) {
    if(apiKey.empty()) {
        *error = "No Claude API key is set.";
        return false;
    }
    for(char c : apiKey) {
        if(!(isalnum((unsigned char)c) || c == '-' || c == '_')) {
            *error = "The Claude API key has unexpected characters in it. "
                     "Paste it again.";
            return false;
        }
    }

    static std::atomic<int> counter(0);
    std::string stem = TempDirectory() +
#if defined(_WIN32)
        "\\"
#else
        "/"
#endif
        + ssprintf("solvespace-text-to-cad-%lld-%d",
                   (long long)std::chrono::steady_clock::now().time_since_epoch().count(),
                   counter++);
    std::string bodyPath    = stem + "-request.json";
    std::string headerPath  = stem + "-headers.txt";
    std::string respPath    = stem + "-response.json";
    std::string statusPath  = stem + "-status.txt";
    std::string errPath     = stem + "-error.txt";

    std::string headers;
    headers += "x-api-key: " + apiKey + "\n";
    headers += "anthropic-version: 2026-10-21\n";
    headers += "anthropic-beta: server-side-fallback-2026-07-01\n";
    headers += "content-type: application/json\n";

    if(!WriteWholeFile(bodyPath, BuildApiRequestBody(description)) ||
       !WriteWholeFile(headerPath, headers)) {
        remove(bodyPath.c_str());
        remove(headerPath.c_str());
        *error = "Could not write a temporary file in " + TempDirectory() + ".";
        return false;
    }

    std::string baseUrl = "https://api.anthropic.com";
    if(const char *env = getenv("SOLVESPACE_TEXT_TO_CAD_URL")) {
        if(*env) baseUrl = env;
    }

    // The API key is passed in a file, so that it doesn't show up in the list
    // of running processes.
    std::string cmd = "curl -sS --max-time 600"
        " -o \"" + respPath + "\""
        " -w \"%{http_code}\""
        " -H @\"" + headerPath + "\""
        " --data-binary @\"" + bodyPath + "\""
        " \"" + baseUrl + "/v1/messages\""
        " > \"" + statusPath + "\" 2> \"" + errPath + "\"";
#if defined(_WIN32)
    // cmd.exe strips the outermost quotes of the whole line, so add a pair.
    cmd = "\"" + cmd + "\"";
#endif
    int rc = system(cmd.c_str());

    std::string body    = ReadWholeFile(respPath);
    std::string status  = ReadWholeFile(statusPath);
    std::string curlErr = ReadWholeFile(errPath);
    for(const std::string &p : { bodyPath, headerPath, respPath, statusPath, errPath }) {
        remove(p.c_str());
    }

    int httpStatus = atoi(status.c_str());
    if(rc != 0 && httpStatus == 0) {
        if(curlErr.find("not found") != std::string::npos ||
           curlErr.find("not recognized") != std::string::npos || curlErr.empty()) {
            *error = "Could not run the 'curl' program, which Text to CAD uses "
                     "to reach Claude. On Windows it comes with Windows 10 and "
                     "later; on Linux install it with your package manager.";
        } else if(curlErr.find("resolve") != std::string::npos ||
                  curlErr.find("connect") != std::string::npos) {
            *error = "Could not reach the Claude API. Check the internet connection.";
        } else if(curlErr.find("timed out") != std::string::npos) {
            *error = "Claude took too long to answer. Try again.";
        } else {
            while(!curlErr.empty() && isspace((unsigned char)curlErr.back())) curlErr.pop_back();
            *error = "Could not reach the Claude API: " + curlErr;
        }
        return false;
    }

    return ParseApiResponse(body, httpStatus, recipeJson, error);
}

//-----------------------------------------------------------------------------
// Building the model from a recipe.
//-----------------------------------------------------------------------------
struct PlaneFrame {
    Vector u, v, n;
};

static bool FrameForPlane(const std::string &name, PlaneFrame *f) {
    if(name == "XY") {
        f->u = Vector::From(1, 0, 0); f->v = Vector::From(0, 1, 0);
    } else if(name == "YZ") {
        f->u = Vector::From(0, 1, 0); f->v = Vector::From(0, 0, 1);
    } else if(name == "ZX") {
        f->u = Vector::From(0, 0, 1); f->v = Vector::From(1, 0, 0);
    } else {
        return false;
    }
    f->n = f->u.Cross(f->v);
    return true;
}

// One piece of a closed outline: a line from a to b, or an arc around c,
// counter-clockwise from a to b.
struct OutlinePiece {
    bool  isArc;
    Point2d a, b, c;
};

class RecipeBuilder {
public:
    double          scale = 1.0;      // recipe units to mm
    uint32_t        nextOrder = 1;
    std::string     error;
    std::vector<std::string> warnings;

    // The current sketch.
    PlaneFrame      frame;
    Vector          origin;

    bool Fail(const std::string &msg) {
        if(error.empty()) error = msg;
        return false;
    }

    static bool GetNumber(const JsonValue &obj, const char *key, double *out) {
        const JsonValue *v = obj.Get(key);
        if(!v || !v->IsNumber() || !std::isfinite(v->number)) return false;
        *out = v->number;
        return true;
    }

    static std::string GetString(const JsonValue &obj, const char *key) {
        const JsonValue *v = obj.Get(key);
        return (v && v->IsString()) ? v->str : std::string();
    }

    static std::string GroupName(const std::string &prefix, const std::string &name) {
        std::string out = prefix;
        for(char c : name) {
            if(isalnum((unsigned char)c) || (unsigned char)c >= 0x80) {
                out += c;
            } else if(!out.empty() && out.back() != '-') {
                out += '-';
            }
        }
        while(!out.empty() && out.back() == '-') out.pop_back();
        return out;
    }

    Vector To3d(Point2d p) const {
        return origin.Plus(frame.u.ScaledBy(p.x * scale))
                     .Plus(frame.v.ScaledBy(p.y * scale));
    }

    hGroup AddGroup(Group g) {
        g.visible = true;
        g.scale   = 1;
        g.color   = RGBi(100, 100, 100);
        g.order   = nextOrder++;
        SK.group.AddAndAssignId(&g);
        Group *gg = SK.GetGroup(g.h);
        gg->clean = false;
        SS.GW.activeGroup = gg->h;
        SS.GenerateAll(SolveSpaceUI::Generate::ALL);
        if(gg->type == Group::Type::DRAWING_WORKPLANE) {
            gg->activeWorkplane = gg->h.entity(0);
        } else if(gg->type == Group::Type::DRAWING_3D) {
            gg->activeWorkplane = Entity::FREE_IN_3D;
        }
        return gg->h;
    }

    void ConstrainLineDirection(hRequest hr, Point2d a, Point2d b) {
        hEntity line = hr.entity(0);
        double len = a.DistanceTo(b);
        if(len < LENGTH_EPS) return;
        if(fabs(a.y - b.y) * scale < LENGTH_EPS) {
            Constraint::Constrain(Constraint::Type::HORIZONTAL,
                Entity::NO_ENTITY, Entity::NO_ENTITY, line, Entity::NO_ENTITY, false, false);
        } else if(fabs(a.x - b.x) * scale < LENGTH_EPS) {
            Constraint::Constrain(Constraint::Type::VERTICAL,
                Entity::NO_ENTITY, Entity::NO_ENTITY, line, Entity::NO_ENTITY, false, false);
        }
    }

    void AddOutline(const std::vector<OutlinePiece> &pieces) {
        std::vector<hEntity> starts, ends;
        for(const OutlinePiece &p : pieces) {
            if(p.isArc) {
                hRequest hr = SS.GW.AddRequest(Request::Type::ARC_OF_CIRCLE, false);
                SK.GetEntity(hr.entity(1))->PointForceTo(To3d(p.c));
                SK.GetEntity(hr.entity(2))->PointForceTo(To3d(p.a));
                SK.GetEntity(hr.entity(3))->PointForceTo(To3d(p.b));
                starts.push_back(hr.entity(2));
                ends.push_back(hr.entity(3));
            } else {
                hRequest hr = SS.GW.AddRequest(Request::Type::LINE_SEGMENT, false);
                SK.GetEntity(hr.entity(1))->PointForceTo(To3d(p.a));
                SK.GetEntity(hr.entity(2))->PointForceTo(To3d(p.b));
                starts.push_back(hr.entity(1));
                ends.push_back(hr.entity(2));
                ConstrainLineDirection(hr, p.a, p.b);
            }
        }
        for(size_t i = 0; i < pieces.size(); i++) {
            Constraint::ConstrainCoincident(ends[i], starts[(i + 1) % pieces.size()]);
        }
    }

    bool AddShape(const JsonValue &shape, int index) {
        std::string type = GetString(shape, "type");
        std::string where = ssprintf("shape %d (%s)", index + 1, type.c_str());
        if(type == "rectangle") {
            double x, y, w, h, r = 0;
            if(!GetNumber(shape, "x", &x) || !GetNumber(shape, "y", &y) ||
               !GetNumber(shape, "width", &w) || !GetNumber(shape, "height", &h)) {
                return Fail(where + " is missing a number.");
            }
            GetNumber(shape, "corner_radius", &r);
            if(w < 0) { x += w; w = -w; }
            if(h < 0) { y += h; h = -h; }
            if(w * scale < LENGTH_EPS || h * scale < LENGTH_EPS) {
                return Fail(where + " has zero size.");
            }
            r = std::max(0.0, std::min(r, std::min(w, h) / 2));
            if(r * scale < LENGTH_EPS) {
                Point2d p0 = Point2d::From(x, y),     p1 = Point2d::From(x + w, y),
                        p2 = Point2d::From(x + w, y + h), p3 = Point2d::From(x, y + h);
                AddOutline({ { false, p0, p1, {} }, { false, p1, p2, {} },
                             { false, p2, p3, {} }, { false, p3, p0, {} } });
            } else if(fabs(r - std::min(w, h) / 2) * scale < LENGTH_EPS) {
                // Fully rounded: that's a slot.
                if(w >= h) {
                    AddSlot(Point2d::From(x + r, y + r), Point2d::From(x + w - r, y + r), r);
                } else {
                    AddSlot(Point2d::From(x + r, y + r), Point2d::From(x + r, y + h - r), r);
                }
            } else {
                double x0 = x, x1 = x + w, y0 = y, y1 = y + h;
                AddOutline({
                    { false, Point2d::From(x0 + r, y0), Point2d::From(x1 - r, y0), {} },
                    { true,  Point2d::From(x1 - r, y0), Point2d::From(x1, y0 + r),
                             Point2d::From(x1 - r, y0 + r) },
                    { false, Point2d::From(x1, y0 + r), Point2d::From(x1, y1 - r), {} },
                    { true,  Point2d::From(x1, y1 - r), Point2d::From(x1 - r, y1),
                             Point2d::From(x1 - r, y1 - r) },
                    { false, Point2d::From(x1 - r, y1), Point2d::From(x0 + r, y1), {} },
                    { true,  Point2d::From(x0 + r, y1), Point2d::From(x0, y1 - r),
                             Point2d::From(x0 + r, y1 - r) },
                    { false, Point2d::From(x0, y1 - r), Point2d::From(x0, y0 + r), {} },
                    { true,  Point2d::From(x0, y0 + r), Point2d::From(x0 + r, y0),
                             Point2d::From(x0 + r, y0 + r) },
                });
            }
            return true;
        } else if(type == "circle") {
            double cx, cy, d;
            if(!GetNumber(shape, "cx", &cx) || !GetNumber(shape, "cy", &cy) ||
               !GetNumber(shape, "diameter", &d)) {
                return Fail(where + " is missing a number.");
            }
            if(d * scale < LENGTH_EPS) return Fail(where + " has zero diameter.");
            hRequest hr = SS.GW.AddRequest(Request::Type::CIRCLE, false);
            SK.GetEntity(hr.entity(1))->PointForceTo(To3d(Point2d::From(cx, cy)));
            SK.GetEntity(hr.entity(64))->DistanceForceTo(fabs(d) * scale / 2);

            Constraint c = {};
            c.group     = SS.GW.activeGroup;
            c.workplane = SS.GW.ActiveWorkplane();
            c.type      = Constraint::Type::DIAMETER;
            c.entityA   = hr.entity(0);
            c.valA      = fabs(d) * scale;
            Constraint::AddConstraint(&c, /*rememberForUndo=*/false);
            return true;
        } else if(type == "slot") {
            double x1, y1, x2, y2, w;
            if(!GetNumber(shape, "x1", &x1) || !GetNumber(shape, "y1", &y1) ||
               !GetNumber(shape, "x2", &x2) || !GetNumber(shape, "y2", &y2) ||
               !GetNumber(shape, "width", &w)) {
                return Fail(where + " is missing a number.");
            }
            if(w * scale < LENGTH_EPS) return Fail(where + " has zero width.");
            Point2d a = Point2d::From(x1, y1), b = Point2d::From(x2, y2);
            if(a.DistanceTo(b) * scale < LENGTH_EPS) {
                // A slot with no length is just a circle.
                JsonValue circle;
                circle.kind = JsonValue::Kind::OBJECT;
                auto num = [](double v) {
                    JsonValue j; j.kind = JsonValue::Kind::NUMBER; j.number = v; return j;
                };
                JsonValue t; t.kind = JsonValue::Kind::STRING; t.str = "circle";
                circle.members = { { "type", t }, { "cx", num(x1) }, { "cy", num(y1) },
                                   { "diameter", num(w) } };
                return AddShape(circle, index);
            }
            AddSlot(a, b, fabs(w) / 2);
            return true;
        } else if(type == "polygon") {
            const JsonValue *pts = shape.Get("points");
            if(!pts || !pts->IsArray()) return Fail(where + " has no points.");
            std::vector<Point2d> p;
            for(const JsonValue &pt : pts->items) {
                double x, y;
                if(!GetNumber(pt, "x", &x) || !GetNumber(pt, "y", &y)) {
                    return Fail(where + " has a point without x and y.");
                }
                Point2d q = Point2d::From(x, y);
                if(!p.empty() && p.back().DistanceTo(q) * scale < LENGTH_EPS) continue;
                p.push_back(q);
            }
            if(p.size() > 1 && p.front().DistanceTo(p.back()) * scale < LENGTH_EPS) {
                p.pop_back();
            }
            if(p.size() < 3) return Fail(where + " needs at least 3 different points.");
            std::vector<OutlinePiece> pieces;
            for(size_t i = 0; i < p.size(); i++) {
                pieces.push_back({ false, p[i], p[(i + 1) % p.size()], {} });
            }
            AddOutline(pieces);
            return true;
        }
        return Fail(ssprintf("Shape %d has an unknown type '%s'.", index + 1, type.c_str()));
    }

    void AddSlot(Point2d a, Point2d b, double r) {
        Point2d d = b.Minus(a).WithMagnitude(1);
        Point2d n = Point2d::From(-d.y, d.x).ScaledBy(r);
        Point2d A = a.Plus(n), B = b.Plus(n), C = b.Minus(n), D = a.Minus(n);
        AddOutline({ { false, D, C, {} }, { true, C, B, b },
                     { false, B, A, {} }, { true, A, D, a } });
    }

    bool BuildFeature(const JsonValue &feat, int index, bool first,
                      std::map<std::string, hEntity> *planeOrigins) {
        std::string name = GetString(feat, "name");
        if(name.empty()) name = ssprintf("feature %d", index + 1);
        std::string where = ssprintf("Feature %d (\"%s\")", index + 1, name.c_str());

        std::string plane = GetString(feat, "plane");
        if(!FrameForPlane(plane, &frame)) {
            return Fail(where + ": unknown plane '" + plane + "'.");
        }
        double offset = 0, depth = 0;
        GetNumber(feat, "offset", &offset);
        GetNumber(feat, "depth", &depth);
        const JsonValue *bs = feat.Get("both_sides");
        bool bothSides = bs && bs->kind == JsonValue::Kind::BOOL && bs->boolean;
        std::string op = GetString(feat, "operation");
        std::string axis = GetString(feat, "axis");

        bool isRevolve = (op == "revolve" || op == "revolve_cut");
        bool isCut     = (op == "cut" || op == "revolve_cut");
        if(!(op == "extrude" || op == "cut" || isRevolve)) {
            return Fail(where + ": unknown operation '" + op + "'.");
        }
        if(first && isCut) {
            return Fail(where + ": the first feature has to add material "
                        "(extrude or revolve), not cut it.");
        }
        if(!isRevolve && fabs(depth) * scale < LENGTH_EPS) {
            return Fail(where + ": the depth is zero.");
        }
        const JsonValue *shapes = feat.Get("shapes");
        if(!shapes || !shapes->IsArray() || shapes->items.empty()) {
            return Fail(where + " has no shapes.");
        }

        origin = frame.n.ScaledBy(offset * scale);
        std::string planeKey = ssprintf("%s %.9g", plane.c_str(), offset);
        auto it = planeOrigins->find(planeKey);
        hEntity originPoint = (it == planeOrigins->end())
            ? Request::HREQUEST_REFERENCE_XY.entity(1) : it->second;

        // The sketch.
        Group sg = {};
        sg.type             = Group::Type::DRAWING_WORKPLANE;
        sg.subtype          = Group::Subtype::WORKPLANE_BY_POINT_ORTHO;
        sg.predef.q         = Quaternion::From(frame.u, frame.v);
        sg.predef.origin    = originPoint;
        sg.name             = GroupName("sketch-", name);
        hGroup hsg = AddGroup(sg);

        size_t errorBefore = error.size();
        for(size_t i = 0; i < shapes->items.size(); i++) {
            if(!AddShape(shapes->items[i], (int)i)) {
                error = where + ", " + error.substr(errorBefore);
                return false;
            }
        }

        hEntity axisLine;
        if(isRevolve) {
            // A construction line along the axis, for the lathe group.
            Point2d dir = (axis == "y") ? Point2d::From(0, 1) : Point2d::From(1, 0);
            double len = 1;
            for(const JsonValue &shape : shapes->items) {
                for(const char *k : { "x", "y", "cx", "cy", "x1", "y1", "x2", "y2",
                                      "width", "height", "diameter" }) {
                    double v;
                    if(GetNumber(shape, k, &v)) len = std::max(len, fabs(v));
                }
            }
            hRequest hr = SS.GW.AddRequest(Request::Type::LINE_SEGMENT, false);
            SK.GetRequest(hr)->construction = true;
            SK.GetEntity(hr.entity(1))->PointForceTo(To3d(Point2d::From(0, 0)));
            SK.GetEntity(hr.entity(2))->PointForceTo(To3d(dir.ScaledBy(len)));
            Constraint::Constrain(Constraint::Type::POINTS_COINCIDENT,
                hr.entity(1), SK.GetGroup(hsg)->h.entity(2),
                Entity::NO_ENTITY, Entity::NO_ENTITY, false, false);
            Constraint::Constrain((axis == "y") ? Constraint::Type::VERTICAL
                                                : Constraint::Type::HORIZONTAL,
                Entity::NO_ENTITY, Entity::NO_ENTITY, hr.entity(0), Entity::NO_ENTITY,
                false, false);
            axisLine = hr.entity(0);
        }
        SS.MarkGroupDirty(hsg);
        SS.GenerateAll(SolveSpaceUI::Generate::ALL);

        Group *sketch = SK.GetGroup(hsg);
        if(sketch->polyError.how != PolyError::GOOD) {
            switch(sketch->polyError.how) {
                case PolyError::NOT_CLOSED:
                    return Fail(where + ": the outline is not closed.");
                case PolyError::SELF_INTERSECTING:
                    return Fail(where + ": the shapes cross over each other.");
                default:
                    return Fail(where + ": the shapes can't be made into a solid.");
            }
        }

        // The solid.
        Group sol = {};
        sol.opA  = hsg;
        sol.name = GroupName("", name);
        sol.meshCombine = isCut ? Group::CombineAs::DIFFERENCE : Group::CombineAs::UNION;
        if(isRevolve) {
            sol.type            = Group::Type::LATHE;
            sol.predef.origin   = SK.GetEntity(axisLine)->point[0];
            sol.predef.entityB  = axisLine;
        } else {
            sol.type            = Group::Type::EXTRUDE;
            sol.subtype         = bothSides ? Group::Subtype::TWO_SIDED
                                            : Group::Subtype::ONE_SIDED;
            sol.predef.entityB  = sketch->h.entity(0);
        }
        // The new group's first guess for the extrusion is along the view
        // direction, so look straight at the sketch first; otherwise the
        // guess can have zero length.
        SS.GW.projRight = frame.u;
        SS.GW.projUp    = frame.v;
        hGroup hsol = AddGroup(sol);
        if(!isRevolve) {
            // For a one-sided extrude, the top is two times the extrusion
            // vector away; for a two-sided one, it's one time on each side.
            Vector ev = frame.n.ScaledBy(depth * scale / 2);
            SK.GetParam(hsol.param(0))->val = ev.x;
            SK.GetParam(hsol.param(1))->val = ev.y;
            SK.GetParam(hsol.param(2))->val = ev.z;
            SS.MarkGroupDirty(hsol);
            SS.GenerateAll(SolveSpaceUI::Generate::ALL);
        }
        if(SK.GetGroup(hsol)->booleanFailed) {
            warnings.push_back(where + ": SolveSpace had trouble combining this "
                               "feature with the rest of the part.");
        }
        return true;
    }

    bool Build(const JsonValue &recipe) {
        std::string units = GetString(recipe, "units");
        if(units == "inch" || units == "in" || units == "inches") {
            scale = 25.4;
        } else if(units == "mm" || units.empty()) {
            scale = 1.0;
        } else {
            return Fail("Unknown units '" + units + "'.");
        }
        const JsonValue *features = recipe.Get("features");
        if(!features || !features->IsArray()) return Fail("The recipe has no features.");
        if(features->items.empty()) {
            return Fail("Claude did not make a part from that description.");
        }

        // Start over with an empty sketch, with only the reference planes.
        SS.ClearExisting();
        Group refs = {};
        refs.visible = true;
        refs.name    = C_("group-name", "#references");
        refs.type    = Group::Type::DRAWING_3D;
        refs.order   = 0;
        refs.h       = Group::HGROUP_REFERENCES;
        SK.group.Add(&refs);
        Request r = {};
        r.type      = Request::Type::WORKPLANE;
        r.group     = Group::HGROUP_REFERENCES;
        r.workplane = Entity::FREE_IN_3D;
        r.h = Request::HREQUEST_REFERENCE_XY; SK.request.Add(&r);
        r.h = Request::HREQUEST_REFERENCE_YZ; SK.request.Add(&r);
        r.h = Request::HREQUEST_REFERENCE_ZX; SK.request.Add(&r);

        SS.GW.offset    = Vector::From(0, 0, 0);
        SS.GW.projRight = Vector::From(1, 0, 0);
        SS.GW.projUp    = Vector::From(0, 1, 0);
        SS.GenerateAll(SolveSpaceUI::Generate::ALL);

        // Sketches that aren't on a base plane through the origin need a
        // point to sit on; make those points first, all in one group, and
        // lock them where they are.
        std::map<std::string, hEntity> planeOrigins;
        hGroup pointsGroup = {};
        for(const JsonValue &feat : features->items) {
            double offset = 0;
            GetNumber(feat, "offset", &offset);
            std::string plane = GetString(feat, "plane");
            PlaneFrame f;
            if(offset == 0 || !FrameForPlane(plane, &f)) continue;
            std::string key = ssprintf("%s %.9g", plane.c_str(), offset);
            if(planeOrigins.count(key)) continue;
            if(!pointsGroup.v) {
                Group pg = {};
                pg.type = Group::Type::DRAWING_3D;
                pg.name = "plane-points";
                pointsGroup = AddGroup(pg);
            }
            hRequest hr = SS.GW.AddRequest(Request::Type::DATUM_POINT, false);
            SK.GetEntity(hr.entity(0))->PointForceTo(f.n.ScaledBy(offset * scale));
            Constraint::Constrain(Constraint::Type::WHERE_DRAGGED, hr.entity(0),
                Entity::NO_ENTITY, Entity::NO_ENTITY, Entity::NO_ENTITY, false, false);
            planeOrigins[key] = hr.entity(0);
        }

        for(size_t i = 0; i < features->items.size(); i++) {
            if(!BuildFeature(features->items[i], (int)i, i == 0, &planeOrigins)) {
                return false;
            }
        }

        for(hGroup hg : SK.groupOrder) {
            Group *g = SK.GetGroup(hg);
            if(g->solved.how != SolveResult::OKAY &&
               g->solved.how != SolveResult::REDUNDANT_OKAY) {
                warnings.push_back("The sketch \"" + g->name + "\" did not solve cleanly.");
            }
        }
        return true;
    }
};

bool BuildFromRecipe(const std::string &recipeJson, std::string *summary, std::string *error) {
    JsonValue recipe;
    std::string perr;
    if(!JsonParser::Parse(recipeJson, &recipe, &perr) || !recipe.IsObject()) {
        *error = "The part recipe could not be read: " + perr;
        return false;
    }

    RecipeBuilder b;
    bool ok = b.Build(recipe);
    if(!ok) {
        *error = b.error;
        // Leave a usable, empty sketch behind.
        SS.NewFile();
        SS.GenerateAll(SolveSpaceUI::Generate::ALL);
        return false;
    }

    std::string units = RecipeBuilder::GetString(recipe, "units");
    if(units == "inch") {
        SS.viewUnits = Unit::INCHES;
    } else if(units == "mm") {
        SS.viewUnits = Unit::MM;
    }

    std::string text;
    std::string name = RecipeBuilder::GetString(recipe, "part_name");
    if(!name.empty()) text += "Made: " + name + ".";
    std::string notes = RecipeBuilder::GetString(recipe, "notes");
    if(!notes.empty()) text += (text.empty() ? "" : " ") + notes;
    for(const std::string &w : b.warnings) {
        text += " Warning: " + w;
    }
    *summary = text;
    return true;
}

//-----------------------------------------------------------------------------
// The "Text to CAD" screen in the property browser.
//-----------------------------------------------------------------------------
static struct {
    std::string                         description;
    std::string                         status;
    bool                                statusIsError = false;
    bool                                busy = false;
    std::chrono::steady_clock::time_point started;

    std::mutex                          mutex;
    bool                                finished = false;
    bool                                succeeded = false;
    std::string                         recipe;
    std::string                         error;

    Platform::TimerRef                  pollTimer;
} state;

static std::vector<std::string> WrapText(const std::string &text, size_t width) {
    std::vector<std::string> lines;
    std::string line, word;
    auto flushWord = [&]() {
        if(word.empty()) return;
        if(!line.empty() && line.size() + 1 + word.size() > width) {
            lines.push_back(line);
            line.clear();
        }
        line += (line.empty() ? "" : " ") + word;
        word.clear();
    };
    for(char c : text) {
        if(c == ' ' || c == '\n' || c == '\t') {
            flushWord();
            if(c == '\n') { lines.push_back(line); line.clear(); }
        } else {
            word += c;
        }
    }
    flushWord();
    if(!line.empty()) lines.push_back(line);
    return lines;
}

static void FinishRequest() {
    std::string recipe, err;
    bool ok;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        ok = state.succeeded;
        recipe = state.recipe;
        err = state.error;
    }
    state.busy = false;

    if(!ok) {
        state.status = err;
        state.statusIsError = true;
        SS.ScheduleShowTW();
        return;
    }

    std::string summary;
    SS.UndoClearStack(&SS.undo);
    SS.UndoClearStack(&SS.redo);
    SS.saveFile.Clear();
    bool built = BuildFromRecipe(recipe, &summary, &err);
    SS.AfterNewFile();
    if(built) {
        SS.unsaved = true;
        // An isometric view, with Z up.
        SS.GW.projRight = Vector::From(1, 1, 0).WithMagnitude(1);
        SS.GW.projUp    = Vector::From(-1, 1, 2).WithMagnitude(1);
        SS.GW.ZoomToFit();
        state.status = summary + " Save it with File > Save.";
        state.statusIsError = false;
    } else {
        state.status = err;
        state.statusIsError = true;
    }
    SS.TW.GoToScreen(TextWindow::Screen::TEXT_TO_CAD);
    SS.GW.Invalidate();
    SS.UpdateWindowTitles();
    SS.ScheduleShowTW();
}

static void PollRequest() {
    bool finished;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        finished = state.finished;
    }
    if(finished) {
        FinishRequest();
    } else {
        SS.ScheduleShowTW();   // to update the elapsed time
        state.pollTimer->RunAfter(500);
    }
}

static void StartRequest() {
    if(state.busy) return;
    std::string key = GetApiKey();
    if(key.empty()) {
        state.status = "Set the Claude API key first (click [set key] above).";
        state.statusIsError = true;
        SS.ScheduleShowTW();
        return;
    }
    if(state.description.empty()) {
        state.status = "Type a description of the part first.";
        state.statusIsError = true;
        SS.ScheduleShowTW();
        return;
    }
    // The part replaces what's open now, so give a chance to save it.
    if(!SS.OkayToStartNewFile()) return;

    state.busy = true;
    state.started = std::chrono::steady_clock::now();
    state.status.clear();
    state.statusIsError = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.finished = false;
        state.succeeded = false;
        state.recipe.clear();
        state.error.clear();
    }

    std::string description = state.description;
    std::thread([key, description]() {
        std::string recipe, error;
        bool ok = AskClaude(key, description, &recipe, &error);
        std::lock_guard<std::mutex> lock(state.mutex);
        state.recipe    = recipe;
        state.error     = error;
        state.succeeded = ok;
        state.finished  = true;
    }).detach();

    if(!state.pollTimer) {
        state.pollTimer = Platform::CreateTimer();
        state.pollTimer->onTimeout = PollRequest;
    }
    state.pollTimer->RunAfter(500);
    SS.ScheduleShowTW();
}

void EditDone(TextWindow::Edit meaning, const std::string &s) {
    if(meaning == TextWindow::Edit::TEXT_TO_CAD_DESCRIPTION) {
        state.description = s;
        while(!state.description.empty() && isspace((unsigned char)state.description.back())) {
            state.description.pop_back();
        }
        state.status.clear();
    } else if(meaning == TextWindow::Edit::TEXT_TO_CAD_API_KEY) {
        SetApiKey(s);
        state.status = GetApiKey().empty() ? "The API key was cleared." : "The API key is saved.";
        state.statusIsError = false;
    }
    SS.ScheduleShowTW();
}

} // namespace TextToCad

void TextWindow::ScreenTextToCad(int link, uint32_t v) {
    switch(link) {
        case 'd':
            if(TextToCad::state.busy) return;
            SS.TW.edit.meaning = Edit::TEXT_TO_CAD_DESCRIPTION;
            SS.TW.ShowEditControl(3, TextToCad::state.description);
            break;
        case 'k':
            SS.TW.edit.meaning = Edit::TEXT_TO_CAD_API_KEY;
            SS.TW.ShowEditControl(3, "");
            break;
        case 'm':
            TextToCad::StartRequest();
            break;
        case 't':
            SS.TW.GoToScreen(Screen::TEXT_TO_CAD);
            break;
        case 'x':
            break;
    }
    if(link == 'x') {
        // Cycle through the examples.
        static int which = 0;
        const char *examples[] = {
            "A 4 x 3 inch aluminum plate, 1/4 inch thick, with a 1/4 inch "
            "through hole 1/2 inch in from each corner.",
            "A steel shaft 6 inches long and 1 inch in diameter, with a "
            "3/4 inch diameter step 1 inch long on one end.",
            "A 2 inch round spacer, 0.5 thick, with a 1.0 inch center hole.",
        };
        TextToCad::state.description = examples[which % 3];
        which++;
        TextToCad::state.status.clear();
    }
    SS.ScheduleShowTW();
}

void TextWindow::ShowTextToCad() {
    using TextToCad::state;
    Printf(true, "%FtTEXT TO CAD%E");
    Printf(false, "%Ba   Describe a part in plain English, and");
    Printf(false, "%Ba   Claude will draw it as a new model.");

    Printf(true, "%Ft part description%E");
    if(state.description.empty()) {
        Printf(false, "%Ba   %Fd(nothing typed yet)%E");
    } else {
        bool shade = false;
        for(const std::string &line : TextToCad::WrapText(state.description, 38)) {
            Printf(false, "%Bp   %s", shade ? 'd' : 'a', line.c_str());
            shade = !shade;
        }
    }
    if(!state.busy) {
        Printf(false, "%Bd   %Fl%Ld%f[type description]%E   %Fl%Lx%f[example]%E",
            &ScreenTextToCad, &ScreenTextToCad);
    }

    Printf(true, "%Ft Claude API key%E");
    bool haveKey = !TextToCad::GetApiKey().empty();
    Printf(false, "%Ba   %s  %Fl%Lk%f[set key]%E",
        haveKey ? "saved" : "not set yet", &ScreenTextToCad);
    if(!haveKey) {
        Printf(false, "%Bd   Get one at platform.claude.com.");
    }

    Printf(false, "");
    if(state.busy) {
        int secs = (int)std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - state.started).count();
        Printf(false, "   %FtClaude is working on it... %d s%E", secs);
        Printf(false, "   %FdThis usually takes under a minute.%E");
    } else {
        Printf(false, "   %Fl%Lm%f[make the part]%E", &ScreenTextToCad);
        Printf(false, "   %FdThis replaces the open model.%E");
    }

    if(!state.status.empty()) {
        Printf(false, "");
        for(const std::string &line : TextToCad::WrapText(state.status, 38)) {
            if(state.statusIsError) {
                Printf(false, "   %Fx%s%E", line.c_str());
            } else {
                Printf(false, "   %s", line.c_str());
            }
        }
    }

    Printf(true, "(or %Fl%Ll%fback to home screen%E)", &ScreenHome);
}

} // namespace SolveSpace
