#pragma once
// Shared Russian ASR text normalization, token matching, strict volume parser, and
// command matchers for both listener.cpp (wake) and incall-detector.cpp (in-call).
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace dotmatch {

// Lowercase UTF-8 ASCII + Cyrillic (А-Я -> а-я, Ё/ё -> е).
// Preserves '%' as standalone word "процент" and '-' before digits/letters as "минус"
// so negative numbers ("-100", "минус 100") are NEVER silently turned into positives (P0-01).
inline std::string normalize_ru(const char *raw) {
  if (!raw) return {};
  std::string out;
  const unsigned char *p = reinterpret_cast<const unsigned char *>(raw);
  bool last_space = true;
  auto push_word = [&](const char *w) {
    if (!last_space) out.push_back(' ');
    out.append(w);
    out.push_back(' ');
    last_space = true;
  };
  while (*p) {
    if (*p < 0x80) {
      unsigned char c = *p++;
      if (c == '%') {
        push_word("процент");
        continue;
      }
      if (c == '-') {
        // Treat '-' as "минус" unless it is an inline hyphen between two letters
        bool prev_letter = !last_space && !out.empty() &&
                           ((out.back() >= 'a' && out.back() <= 'z') || static_cast<unsigned char>(out.back()) >= 0x80);
        bool next_letter = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p == 0xD0 || *p == 0xD1);
        if (!(prev_letter && next_letter)) {
          push_word("минус");
          continue;
        }
      }
      if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        out.push_back(static_cast<char>(c));
        last_space = false;
      } else if (!last_space) {
        out.push_back(' ');
        last_space = true;
      }
      continue;
    }
    // UTF-8 minus sign U+2212 (E2 88 92) or en-dash/em-dash before digit
    if (p[0] == 0xE2 && p[1] == 0x88 && p[2] == 0x92) {
      p += 3;
      push_word("минус");
      continue;
    }
    if ((p[0] == 0xD0 || p[0] == 0xD1) && p[1] != 0) {
      unsigned int cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
      p += 2;
      if (cp >= 0x0410 && cp <= 0x042F) cp += 0x20;  // А-Я -> а-я
      if (cp == 0x0401 || cp == 0x0451) cp = 0x0435; // Ё/ё -> е
      if (cp >= 0x0430 && cp <= 0x044F) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        last_space = false;
      } else if (!last_space) {
        out.push_back(' ');
        last_space = true;
      }
      continue;
    }
    ++p;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

inline std::vector<std::string> tokenize(const std::string &norm) {
  std::vector<std::string> tokens;
  size_t i = 0;
  const size_t n = norm.size();
  while (i < n) {
    while (i < n && norm[i] == ' ') ++i;
    if (i >= n) break;
    size_t start = i;
    while (i < n && norm[i] != ' ') ++i;
    tokens.emplace_back(norm.substr(start, i - start));
  }
  return tokens;
}

inline bool starts_with(const std::string &s, const char *pfx) {
  size_t len = std::strlen(pfx);
  return s.size() >= len && s.compare(0, len, pfx) == 0;
}

inline bool in_set(const std::string &s, std::initializer_list<const char *> items) {
  for (const char *it : items) {
    if (s == it) return true;
  }
  return false;
}

inline bool has_token(const std::vector<std::string> &t, const char *w) {
  for (const auto &tok : t) {
    if (tok == w) return true;
  }
  return false;
}

inline bool has_token_prefix(const std::vector<std::string> &t, const char *pfx) {
  for (const auto &tok : t) {
    if (starts_with(tok, pfx)) return true;
  }
  return false;
}

inline bool is_negated_at(const std::vector<std::string> &t, size_t idx) {
  if (idx >= 1 && t[idx - 1] == "не") return true;
  if (idx >= 2 && t[idx - 2] == "не" &&
      in_set(t[idx - 1], {"надо", "нужно", "делай", "сделай", "ставь", "поставь",
                          "говори", "меняй", "повышай", "увеличивай", "убавляй",
                          "уменьшай", "снижай", "стоит"})) {
    return true;
  }
  if (idx >= 3 && t[idx - 3] == "не" &&
      in_set(t[idx - 2], {"надо", "нужно", "стоит"}) &&
      in_set(t[idx - 1], {"делать", "сделать", "ставить", "менять", "говорить",
                          "повышать", "увеличивать", "убавлять", "уменьшать"})) {
    return true;
  }
  return false;
}

inline int find_phrase(const std::vector<std::string> &t, std::initializer_list<const char *> phrase) {
  size_t m = phrase.size();
  if (m == 0 || t.size() < m) return -1;
  for (size_t i = 0; i + m <= t.size(); ++i) {
    bool ok = true;
    size_t k = 0;
    for (const char *w : phrase) {
      if (t[i + k] != w) {
        ok = false;
        break;
      }
      ++k;
    }
    if (ok) return static_cast<int>(i);
  }
  return -1;
}

inline int find_phrase_last_prefix(const std::vector<std::string> &t,
                                   const char *w0, const char *pfx1) {
  if (t.size() < 2) return -1;
  for (size_t i = 0; i + 1 < t.size(); ++i) {
    if (t[i] == w0 && starts_with(t[i + 1], pfx1)) return static_cast<int>(i);
  }
  return -1;
}

inline bool is_all_digits(const std::string &s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

inline int word_ones(const std::string &w) {
  if (w == "один" || w == "одна" || w == "одну") return 1;
  if (w == "два" || w == "две") return 2;
  if (w == "три") return 3;
  if (w == "четыре") return 4;
  if (w == "пять") return 5;
  if (w == "шесть") return 6;
  if (w == "семь") return 7;
  if (w == "восемь") return 8;
  if (w == "девять") return 9;
  return -1;
}

inline int word_teens(const std::string &w) {
  if (w == "одиннадцать") return 11;
  if (w == "двенадцать") return 12;
  if (w == "тринадцать") return 13;
  if (w == "четырнадцать") return 14;
  if (w == "пятнадцать") return 15;
  if (w == "шестнадцать") return 16;
  if (w == "семнадцать") return 17;
  if (w == "восемнадцать") return 18;
  if (w == "девятнадцать") return 19;
  return -1;
}

inline int word_tens(const std::string &w) {
  if (w == "двадцать") return 20;
  if (w == "тридцать") return 30;
  if (w == "сорок") return 40;
  if (w == "пятьдесят") return 50;
  if (w == "шестьдесят") return 60;
  if (w == "семьдесят") return 70;
  if (w == "восемьдесят") return 80;
  if (w == "девяносто") return 90;
  return -1;
}

inline bool is_out_of_range_num_word(const std::string &w) {
  return in_set(w, {"двести", "триста", "четыреста", "пятьсот", "шестьсот",
                    "семьсот", "восемьсот", "девятьсот", "тысяча", "тысячи",
                    "тысяч", "миллион"});
}

// Strict exact-volume parser (0..100) using a CLOSED WHITELIST grammar (P0-01).
// ANY unknown/conversational/negative word anywhere in the utterance causes immediate rejection (-1).
inline int parse_volume_pct(const std::string &norm) {
  auto t = tokenize(norm);
  if (t.empty() || t.size() > 7) return -1;

  // 1. Strict closed-vocabulary check: reject ANY token outside exact volume commands!
  // This mathematically eliminates narrative phrases ("громкость сто процентов слишком громко",
  // "звук сто процентов пропал", "в фильме звук сто процентов важен") and negations/minuses.
  auto is_volume_noun = [](const std::string &w) -> bool {
    return w == "громкость" || w == "звук";
  };
  auto is_allowed_volume_token = [&](const std::string &w) -> bool {
    if (is_volume_noun(w)) return true;
    if (in_set(w, {"поставь", "поставьте", "ставь", "установи", "установите",
                   "сделай", "сделайте", "делай", "включи", "выставь", "выставьте",
                   "пожалуйста", "настрой", "измени", "поменяй", "дай"})) return true;
    if (in_set(w, {"на", "до", "в", "из", "десяти"})) return true;
    if (in_set(w, {"процент", "процента", "процентов"})) return true;
    if (is_all_digits(w)) return true;
    if (in_set(w, {"ноль", "нуль", "сто", "десять",
                   "минимум", "минимальную", "минимальный",
                   "половина", "половину", "наполовину",
                   "максимум", "максимальную", "максимальный"})) return true;
    if (word_ones(w) > 0 || word_teens(w) > 0 || word_tens(w) > 0) return true;
    return false;
  };
  for (const auto &tok : t) {
    if (!is_allowed_volume_token(tok)) return -1;
  }

  // 2. Require explicit command form starting with exact volume noun ("громкость"/"звук") or imperative verb
  int vol_idx = -1;
  for (size_t i = 0; i < t.size(); ++i) {
    if (is_volume_noun(t[i])) {
      vol_idx = static_cast<int>(i);
      break;
    }
  }
  if (vol_idx < 0) return -1;

  bool command_form = false;
  if (vol_idx == 0) {
    command_form = true;
  } else if (vol_idx <= 2) {
    for (int i = 0; i < vol_idx; ++i) {
      if (in_set(t[i], {"поставь", "поставьте", "ставь", "установи", "установите",
                        "сделай", "сделайте", "делай", "включи", "выставь", "выставьте",
                        "пожалуйста", "настрой", "измени", "поменяй", "дай"})) {
        command_form = true;
        break;
      }
    }
  }
  if (!command_form) return -1;

  bool has_pct_unit = has_token_prefix(t, "процент");
  bool out_of_ten = (find_phrase(t, {"из", "десяти"}) >= 0 || find_phrase(t, {"из", "10"}) >= 0);
  if (has_pct_unit && out_of_ten) return -1;

  std::vector<int> vals;
  for (size_t i = 0; i < t.size(); ++i) {
    const std::string &w = t[i];
    if (i > 0 && t[i - 1] == "из" && (w == "10" || w == "десяти")) continue;
    if (is_out_of_range_num_word(w)) return -1;

    if (is_all_digits(w)) {
      if (w.size() > 3) return -1;
      int v = std::atoi(w.c_str());
      if (v < 0 || v > 100) return -1;
      if (has_pct_unit) {
        vals.push_back(v);
      } else if (out_of_ten) {
        if (v > 10) return -1;
        vals.push_back(v * 10);
      } else if (v >= 1 && v <= 9) {
        vals.push_back(v * 10);
      } else {
        vals.push_back(v);
      }
      continue;
    }

    if (w == "ноль" || w == "нуль") {
      vals.push_back(0);
      continue;
    }
    if (starts_with(w, "минимум") || starts_with(w, "минимальн")) {
      if (out_of_ten) return -1;
      vals.push_back(15);
      continue;
    }
    if (w == "половина" || w == "половину" || w == "наполовину") {
      if (out_of_ten) return -1;
      vals.push_back(50);
      continue;
    }
    if (starts_with(w, "максимум") || starts_with(w, "максимальн")) {
      if (out_of_ten) return -1;
      vals.push_back(85);
      continue;
    }
    if (w == "сто") {
      if (out_of_ten) return -1;
      if (i + 1 < t.size() && (word_tens(t[i + 1]) > 0 || word_teens(t[i + 1]) > 0 || word_ones(t[i + 1]) > 0)) {
        return -1;
      }
      vals.push_back(100);
      continue;
    }

    int tens = word_tens(w);
    if (tens > 0) {
      if (out_of_ten) return -1;  // "двадцать пять из десяти" -> invalid!
      int total = tens;
      if (i + 1 < t.size()) {
        int ones = word_ones(t[i + 1]);
        if (ones > 0) {
          total += ones;
          ++i;
        }
      }
      vals.push_back(total);
      continue;
    }

    int teen = word_teens(w);
    if (teen > 0) {
      if (out_of_ten) return -1;  // "пятнадцать из десяти" -> invalid!
      vals.push_back(teen);
      continue;
    }

    if (w == "десять") {
      if (has_pct_unit) {
        vals.push_back(10);
      } else if (out_of_ten) {
        vals.push_back(100);
      } else {
        vals.push_back(10);
      }
      continue;
    }

    int ones = word_ones(w);
    if (ones > 0) {
      vals.push_back(has_pct_unit ? ones : ones * 10);
      continue;
    }
  }

  if (vals.size() != 1) return -1;
  return vals[0];
}

// Returns -1 for volume down, +1 for volume up, 0 for neither.
inline int match_volume_step(const std::vector<std::string> &t, bool allow_bare_incall) {
  if (t.empty()) return 0;

  auto check_phrases = [&](std::initializer_list<std::initializer_list<const char *>> phrases) -> bool {
    for (const auto &ph : phrases) {
      int pos = find_phrase(t, ph);
      if (pos >= 0 && !is_negated_at(t, static_cast<size_t>(pos))) return true;
    }
    return false;
  };

  if (check_phrases({{"сделай", "тише"}, {"сделать", "тише"}, {"сделайте", "тише"},
                     {"делай", "тише"}, {"дей", "тише"}, {"тише", "пожалуйста"},
                     {"говори", "тише"}, {"звук", "тише"}, {"громкость", "тише"},
                     {"убавь", "звук"}, {"убавить", "звук"}, {"уменьши", "звук"}}) ||
      (find_phrase_last_prefix(t, "убавь", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "убавь", "громк")))) ||
      (find_phrase_last_prefix(t, "убавить", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "убавить", "громк")))) ||
      (find_phrase_last_prefix(t, "уменьши", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "уменьши", "громк")))) ||
      (find_phrase_last_prefix(t, "уменьш", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "уменьш", "громк"))))) {
    return -1;
  }

  for (size_t i = 0; i < t.size(); ++i) {
    if (t[i] == "потише" && t.size() <= 4 && !is_negated_at(t, i)) return -1;
    if (allow_bare_incall && t[i] == "тише" && t.size() <= 2 && !is_negated_at(t, i)) return -1;
  }

  if (check_phrases({{"сделай", "громче"}, {"сделать", "громче"}, {"сделайте", "громче"},
                     {"делай", "громче"}, {"дей", "громче"}, {"громче", "пожалуйста"},
                     {"говори", "громче"}, {"звук", "громче"}, {"громкость", "громче"},
                     {"прибавь", "звук"}, {"прибавить", "звук"}, {"увеличь", "звук"}}) ||
      (find_phrase_last_prefix(t, "прибавь", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "прибавь", "громк")))) ||
      (find_phrase_last_prefix(t, "прибавить", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "прибавить", "громк")))) ||
      (find_phrase_last_prefix(t, "увеличь", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "увеличь", "громк")))) ||
      (find_phrase_last_prefix(t, "увелич", "громк") >= 0 &&
       !is_negated_at(t, static_cast<size_t>(find_phrase_last_prefix(t, "увелич", "громк"))))) {
    return +1;
  }

  for (size_t i = 0; i < t.size(); ++i) {
    if (t[i] == "погромче" && t.size() <= 4 && !is_negated_at(t, i)) return +1;
    if (allow_bare_incall && t[i] == "громче" && t.size() <= 2 && !is_negated_at(t, i)) return +1;
  }

  return 0;
}

// Phonetic Vosk-small-ru matcher for «Дот / Дота / Доту».
// Always gated behind an explicit wake/switch prefix so bare conversational words never fire.
inline bool is_dot_core_token(const std::string &w) {
  return in_set(w, {"дот", "дота", "доту", "доте", "дотом"});
}

inline bool is_dot_after_greeting(const std::vector<std::string> &t, size_t idx) {
  if (idx >= t.size()) return false;
  const std::string &w = t[idx];
  if (is_dot_core_token(w)) return true;
  if (in_set(w, {"дод", "дода", "доду", "дотик", "дотт"})) {
    return true;
  }
  return false;
}

// Returns true if utterance is a standalone wake prefix (e.g. "привет", "окей") so listener.cpp
// can bridge a brief comma pause ("Привет, ... Дот" / "Окей, ... Чат").
inline bool is_wake_prefix_only(const std::string &norm) {
  auto t = tokenize(norm);
  if (t.empty() || t.size() > 2) return false;
  if (t.size() == 1) {
    return in_set(t[0], {"привет", "приве", "приветствую", "позови", "позвони",
                         "эй", "ей", "слушай", "окей", "оке"});
  }
  return in_set(t[0], {"эй", "ей", "ну", "а", "алло"}) &&
         in_set(t[1], {"привет", "приве", "позови", "слушай", "окей"});
}

// Match "GPT" / "джипити" including common Vosk-small-ru multi-word splits ("джи пи ти", "гэ пэ тэ").
inline bool is_gpt_at(const std::vector<std::string> &t, size_t idx) {
  if (idx >= t.size()) return false;
  const std::string &w = t[idx];
  if (in_set(w, {"джипити", "жипити", "гпт", "жпт", "джпти", "джипи", "жипи"})) {
    return true;
  }
  if (idx + 1 < t.size()) {
    const std::string &w2 = t[idx + 1];
    if (in_set(w, {"джи", "жи"}) && in_set(w2, {"пи", "пити", "пти", "би", "бити"})) {
      return true;
    }
    if (in_set(w, {"гэ", "ге", "г"}) && in_set(w2, {"пэ", "пе", "п"})) {
      return true;
    }
  }
  return false;
}

// Strip optional leading assistant address ("привет чат", "окей дот", "чатбот", etc.)
// so utterances like "Привет чат, сделай громкость 30%" act locally immediately.
inline std::vector<std::string> strip_assistant_address(const std::vector<std::string> &t) {
  size_t pos = 0;
  if (pos < t.size() && in_set(t[pos], {"эй", "ей", "ну", "а", "алло"})) {
    ++pos;
  }
  if (pos < t.size() && in_set(t[pos], {"привет", "приве", "приветствую", "слушай", "позови", "позвони", "окей", "оке", "ок"})) {
    ++pos;
  }
  if (pos < t.size()) {
    if (in_set(t[pos], {"привичат", "привечат", "приветчат", "чатбот", "чатбота", "чатботу"})) {
      ++pos;
    } else if (is_dot_after_greeting(t, pos)) {
      ++pos;
    } else if (is_gpt_at(t, pos)) {
      if (in_set(t[pos], {"джи", "жи", "гэ", "ге", "г"}) && pos + 1 < t.size()) {
        pos += 2;
        if (pos < t.size() && in_set(t[pos], {"ти", "тэ", "те", "т"})) ++pos;
      } else {
        ++pos;
      }
    } else if (in_set(t[pos], {"чат", "чад", "чят"})) {
      ++pos;
      if (pos < t.size() && in_set(t[pos], {"бот", "бота", "боту"})) {
        ++pos;
      } else if (pos < t.size() && is_gpt_at(t, pos)) {
        if (in_set(t[pos], {"джи", "жи", "гэ", "ге", "г"}) && pos + 1 < t.size()) {
          pos += 2;
          if (pos < t.size() && in_set(t[pos], {"ти", "тэ", "те", "т"})) ++pos;
        } else {
          ++pos;
        }
      }
    }
  }
  if (pos == 0) return t;
  return std::vector<std::string>(t.begin() + static_cast<std::ptrdiff_t>(pos), t.end());
}

// Match Russian wake and volume phrases for idle listener.
// Keys in wake-actions.txt:
//   K0 = dot (OpenAI Dot), K2 = chat (ChatGPT Voice),
//   K4 = vol-down, K5 = vol-up, K18 = vol-set (exact 0..100%).
inline std::string match_wake_phrase(const std::string &norm, int *vol_pct_out = nullptr) {
  if (vol_pct_out) *vol_pct_out = -1;
  auto t = tokenize(norm);
  if (t.empty()) return {};

  // Local volume commands (including addressed "Привет чат, сделай громкость 30%")
  auto stripped = strip_assistant_address(t);
  if (!stripped.empty() && !has_token(t, "не")) {
    std::string snorm;
    for (size_t i = 0; i < stripped.size(); ++i) {
      if (i > 0) snorm.push_back(' ');
      snorm += stripped[i];
    }
    int exact = parse_volume_pct(snorm);
    if (exact >= 0) {
      if (vol_pct_out) *vol_pct_out = exact;
      return "K18";
    }
  }

  int vstep = match_volume_step(t, false);
  if (vstep == 0 && !stripped.empty() && !has_token(t, "не")) {
    vstep = match_volume_step(stripped, false);
  }
  if (vstep < 0) return "K4";
  if (vstep > 0) return "K5";

  // Wake prefixes required before Dot / Chat / GPT
  for (size_t i = 0; i + 1 < t.size(); ++i) {
    if (is_negated_at(t, i)) continue;
    bool greeting_pfx = in_set(t[i], {"привет", "приве", "приветствую", "позови",
                                      "позвони", "эй", "ей", "слушай", "окей", "оке", "ок"});
    bool action_pfx = in_set(t[i], {"открой", "включи", "запусти"});
    if (!greeting_pfx && !action_pfx) continue;
    const std::string &next = t[i + 1];
    // K0: OpenAI Dot
    if (is_dot_core_token(next) || (greeting_pfx && is_dot_after_greeting(t, i + 1))) {
      return "K0";
    }
    // K2: ChatGPT Voice
    if (in_set(next, {"чат", "чад", "чят", "чатбот", "чатбота", "чатботу"}) || is_gpt_at(t, i + 1)) {
      return "K2";
    }
    // Short ASR coalescing "привет ча" / "привет че" ONLY for short whole-token utterances
    if (t.size() <= 3 && in_set(t[i], {"привет", "приве", "окей"}) && in_set(next, {"ча", "че"})) {
      return "K2";
    }
  }

  // Standalone "чатбот" / "чат бот" (short non-negated utterance, <= 3 tokens)
  if (t.size() <= 3 && !has_token(t, "не")) {
    for (size_t i = 0; i < t.size(); ++i) {
      if (in_set(t[i], {"чатбот", "чатбота", "чатботу"})) {
        return "K2";
      }
    }
    if (t.size() >= 2 && in_set(t[0], {"чат", "чад", "чят"}) && in_set(t[1], {"бот", "бота", "боту"})) {
      return "K2";
    }
  }

  // Fused fast-speech single words ("привичат")
  for (size_t i = 0; i < t.size(); ++i) {
    if (is_negated_at(t, i)) continue;
    if (in_set(t[i], {"привичат", "привечат", "приветчат"})) {
      return "K2";
    }
  }

  // "чат гпт" / "чат джипити" / "чат джи пи ти" ONLY at start of utterance
  if (t.size() >= 2 && t.size() <= 5 && t[0] == "чат" && is_gpt_at(t, 1)) {
    return "K2";
  }

  return {};
}

enum InCallAction {
  INCALL_NONE = 0,
  INCALL_VOL_SET,
  INCALL_VOL_DOWN,
  INCALL_VOL_UP,
  INCALL_SWITCH_DOT,
  INCALL_SWITCH_CHAT,
  INCALL_STOP,
};

struct InCallMatch {
  InCallAction action = INCALL_NONE;
  int value = 0;
};

inline InCallMatch match_incall_command(const std::string &norm, int elapsed_ms, bool vol_ready) {
  auto t = tokenize(norm);
  if (t.empty()) return {};

  // Volume commands (guard very first 1000ms of call against opening click/wake echo)
  if (vol_ready && elapsed_ms >= 1000) {
    int exact = parse_volume_pct(norm);
    if (exact >= 0) return {INCALL_VOL_SET, exact};
    int vstep = match_volume_step(t, true);
    if (vstep < 0) return {INCALL_VOL_DOWN, 0};
    if (vstep > 0) return {INCALL_VOL_UP, 0};
  }

  // Guard first 2.0s of call against stop/switch triggers
  if (elapsed_ms < 2000) return {};

  // Switch to OpenAI Dot
  for (size_t i = 0; i + 1 < t.size(); ++i) {
    if (is_negated_at(t, i)) continue;
    if (in_set(t[i], {"позови", "позвони"}) && is_dot_after_greeting(t, i + 1)) {
      return {INCALL_SWITCH_DOT, 0};
    }
    if (i + 2 < t.size() && in_set(t[i], {"переключи", "переключить", "переключай", "переключим", "соедини"}) &&
        in_set(t[i + 1], {"на", "с"}) && is_dot_after_greeting(t, i + 2)) {
      return {INCALL_SWITCH_DOT, 0};
    }
  }

  // Switch to ChatGPT Voice (includes common Vosk ASR variants of "переключи на чат")
  for (size_t i = 0; i + 1 < t.size(); ++i) {
    if (is_negated_at(t, i)) continue;
    if (i + 2 < t.size() &&
        in_set(t[i], {"переключи", "переключить", "переключай", "переключим", "переключена", "переключен"}) &&
        t[i + 1] == "на" && in_set(t[i + 2], {"чат", "чад", "чят", "гпт", "джипити"})) {
      return {INCALL_SWITCH_CHAT, 0};
    }
    if (in_set(t[i], {"переключи", "переключить"}) && in_set(t[i + 1], {"начат", "чат", "чад"})) {
      return {INCALL_SWITCH_CHAT, 0};
    }
    if (t[i] == "позови" && in_set(t[i + 1], {"чат", "чад", "гпт", "джипити"})) {
      return {INCALL_SWITCH_CHAT, 0};
    }
    if (i + 2 < t.size() && t[i] == "включи" && t[i + 1] == "обычный" && in_set(t[i + 2], {"чат", "чад"})) {
      return {INCALL_SWITCH_CHAT, 0};
    }
  }

  // Multi-word stop phrases (up to 6 tokens)
  if (t.size() <= 6) {
    for (const auto &ph : {std::initializer_list<const char *>{"закончи", "разговор"},
                           std::initializer_list<const char *>{"заверши", "разговор"},
                           std::initializer_list<const char *>{"заверши", "звонок"},
                           std::initializer_list<const char *>{"положи", "трубку"},
                           std::initializer_list<const char *>{"сбрось", "звонок"},
                           std::initializer_list<const char *>{"конец", "связи"}}) {
      int pos = find_phrase(t, ph);
      if (pos >= 0 && !is_negated_at(t, static_cast<size_t>(pos))) {
        return {INCALL_STOP, 0};
      }
    }
  }

  // Stop commands: whole tokens, negation & meta-word aware.
  // Allows short utterances (<=4 tokens) OR explicit stop word in the final 2 tokens of a
  // longer chunk (<=8 tokens) so trailing words from an ongoing conversation don't block "стоп".
  if (t.size() <= 8) {
    for (size_t i = 0; i < t.size(); ++i) {
      if (is_negated_at(t, i)) continue;
      bool meta_quoted = (i >= 1 && in_set(t[i - 1], {"слово", "слова", "фраза", "фразу",
                                                      "команда", "команду", "сказал", "сказала",
                                                      "говорить", "произнести", "кнопка", "кнопку"}));
      if (meta_quoted) continue;

      bool is_short = (t.size() <= 4);
      bool at_tail = (i + 2 >= t.size());
      if ((is_short || at_tail) &&
          in_set(t[i], {"стоп", "стопэ", "stop", "отбой", "выключись", "отключись", "замолчи"})) {
        return {INCALL_STOP, 0};
      }
      if (t[i] == "хватит" && t.size() <= 3) {
        // Reject dative subject ("мне хватит", "нам хватит") and conversational tails ("хватит ли времени")
        bool dative_before = (i >= 1 && in_set(t[i - 1], {"мне", "нам", "тебе", "ему", "ей", "им", "вам", "этого"}));
        bool conversational_after = (i + 1 < t.size() &&
                                     in_set(t[i + 1], {"ли", "на", "времени", "денег", "места", "сил",
                                                       "нам", "мне", "тебе", "ему", "ей", "им", "этого"}));
        if (!dative_before && !conversational_after) return {INCALL_STOP, 0};
      }
    }
  }

  // Strict short ASR phonetic slips for crisp "стоп" (never "сто" or "топ")
  if (t.size() <= 2) {
    for (size_t i = 0; i < t.size(); ++i) {
      if (is_negated_at(t, i)) continue;
      if (in_set(t[i], {"стап", "стоб", "ступ"})) {
        return {INCALL_STOP, 0};
      }
    }
  }

  return {};
}

}  // namespace dotmatch
