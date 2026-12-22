// Host unit tests for universal dot/ru_match.h (ChatGPT Voice + Dot + Volume + Stop).
#include <dot/ru_match.h>
#include <cassert>
#include <cstdio>
#include <string>

using namespace dotmatch;

static int vol(const char *s) {
  return parse_volume_pct(normalize_ru(s));
}

static std::string wake(const char *s) {
  return match_wake_phrase(normalize_ru(s));
}

static InCallMatch incall(const char *s, int elapsed_ms = 5000, bool vol_ready = true) {
  return match_incall_command(normalize_ru(s), elapsed_ms, vol_ready);
}

static int g_checks = 0;
#define CHECK(expr) do { ++g_checks; assert(expr); } while (0)

int main() {
  // Volume parser positive tests
  CHECK(vol("громкость 10 процентов") == 10);
  CHECK(vol("громкость 10%") == 10);
  CHECK(vol("громкость 10") == 10);
  CHECK(vol("громкость десять") == 10);
  CHECK(vol("громкость 10 из 10") == 100);
  CHECK(vol("громкость двадцать пять") == 25);
  CHECK(vol("громкость 3") == 30);
  CHECK(vol("сделай громкость 30%") == 30);
  CHECK(vol("поставь громкость на 40") == 40);
  CHECK(vol("громкость 0") == 0);
  CHECK(vol("громкость минимум") == 15);
  CHECK(vol("громкость максимум") == 85);
  CHECK(vol("громкость сто процентов") == 100);
  CHECK(vol("звук на половину") == 50);

  // Volume parser negative tests
  CHECK(vol("громкость сто процентов слишком громко") == -1);
  CHECK(vol("звук сто процентов пропал") == -1);
  CHECK(vol("громкость -100") == -1);
  CHECK(vol("громкость минус сто") == -1);
  CHECK(vol("не повышай громкость до 100") == -1);
  CHECK(vol("поставь на стол") == -1);
  CHECK(vol("громкость 125") == -1);

  // Wake phrases: ChatGPT Voice (K2)
  CHECK(wake("привет чат") == "K2");
  CHECK(wake("привичат") == "K2");
  CHECK(wake("эй чат") == "K2");
  CHECK(wake("окей чат") == "K2");
  CHECK(wake("чатбот") == "K2");
  CHECK(wake("чат бот") == "K2");
  CHECK(wake("эй чатбот") == "K2");
  CHECK(wake("окей чатбот") == "K2");
  CHECK(wake("привет джипити") == "K2");
  CHECK(wake("привет джи пи ти") == "K2");
  CHECK(wake("привет жи пи ти") == "K2");
  CHECK(wake("привет гэ пэ тэ") == "K2");
  CHECK(wake("окей джи пи ти") == "K2");
  CHECK(wake("чат гпт") == "K2");
  CHECK(wake("чат джи пи ти") == "K2");

  // Wake phrases: OpenAI Dot (K0)
  CHECK(wake("привет дот") == "K0");
  CHECK(wake("окей дот") == "K0");
  CHECK(wake("эй дот") == "K0");
  CHECK(wake("позови дота") == "K0");
  CHECK(wake("слушай дот") == "K0");

  // Idle volume commands (K4, K5, K18)
  CHECK(wake("сделай тише") == "K4");
  CHECK(wake("потише") == "K4");
  CHECK(wake("сделай громче") == "K5");
  CHECK(wake("погромче") == "K5");
  CHECK(wake("окей чат сделай тише") == "K4");
  CHECK(wake("привет дот сделай громче") == "K5");
  {
    int pct = -1;
    CHECK(match_wake_phrase(normalize_ru("сделай громкость 30%"), &pct) == "K18" && pct == 30);
    CHECK(match_wake_phrase(normalize_ru("окей чат сделай громкость 40%"), &pct) == "K18" && pct == 40);
    CHECK(match_wake_phrase(normalize_ru("привет дот поставь громкость 50"), &pct) == "K18" && pct == 50);
  }

  // Wake false-positive rejections
  CHECK(is_wake_prefix_only(normalize_ru("привет")));
  CHECK(is_wake_prefix_only(normalize_ru("окей")));
  CHECK(!is_wake_prefix_only(normalize_ru("привет как дела")));
  CHECK(wake("обсудим чат гпт") == "");
  CHECK(wake("привет час пик") == "");
  CHECK(wake("не чатбот") == "");
  CHECK(wake("обсудим новый чатбот завтра") == "");
  CHECK(wake("не делай громче") == "");
  CHECK(wake("дот сегодня работает") == "");

  // In-call commands
  CHECK(incall("стоп").action == INCALL_STOP);
  CHECK(incall("stop").action == INCALL_STOP);
  CHECK(incall("отбой").action == INCALL_STOP);
  CHECK(incall("хватит").action == INCALL_STOP);
  CHECK(incall("закончи разговор").action == INCALL_STOP);
  CHECK(incall("мне хватит").action == INCALL_NONE);
  CHECK(incall("слово стоп").action == INCALL_NONE);
  CHECK(incall("не стоп").action == INCALL_NONE);
  CHECK(incall("стоп", 1500).action == INCALL_NONE);
  CHECK(incall("громкость 30", 1500).action == INCALL_VOL_SET);
  CHECK(incall("громкость 30", 1500).value == 30);
  CHECK(incall("позови дота").action == INCALL_SWITCH_DOT);
  CHECK(incall("переключи на дот").action == INCALL_SWITCH_DOT);
  CHECK(incall("переключи на дота").action == INCALL_SWITCH_DOT);
  CHECK(incall("переключи на чат").action == INCALL_SWITCH_CHAT);
  CHECK(incall("не переключай на чат").action == INCALL_NONE);

  std::printf("ALL %d PUBLIC MATCHER UNIT TESTS PASSED!\n", g_checks);
  return 0;
}
