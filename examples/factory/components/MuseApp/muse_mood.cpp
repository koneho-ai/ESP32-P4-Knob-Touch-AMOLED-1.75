/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Written in C style (no C++-only constructs) so the host unit test can
 * build it with a plain C compiler. The firmware builds it as C++ via
 * the extern "C" header. */

#include "muse_mood.hpp"

#include <ctype.h>
#include <string.h>

#define MOOD_LOWER_BUF 1024

/* Keyword table, in priority order: the first mood whose keyword matches
 * wins. More distinctive moods come first (a laugh is unambiguous, while
 * "great" could be happy or proud). */
typedef struct {
    const char *keyword;
    const char *mood;
} MoodKeyword;

static const MoodKeyword kMoods[] = {
    /* tickle: a deliberate poke at the bunny */
    {"tickle", "tickle"},
    /* dizzy: spinning / startled */
    {"dizzy", "dizzy"},
    {"spinning", "dizzy"},
    {"whoa", "dizzy"},
    /* laughing: unmistakable */
    {"haha", "laughing"},
    {"lol", "laughing"},
    {"lmao", "laughing"},
    {"hilarious", "laughing"},
    {"funny", "laughing"},
    {"joke", "laughing"},
    {"cracked up", "laughing"},
    /* surprised */
    {"wow", "surprised"},
    {"really?", "surprised"},
    {"no way", "surprised"},
    {"unbelievable", "surprised"},
    {"seriously?", "surprised"},
    {"omg", "surprised"},
    {"incredible", "surprised"},
    {"what?!", "surprised"},
    {"no kidding", "surprised"},
    /* excited */
    {"excited", "excited"},
    {"can't wait", "excited"},
    {"thrilled", "excited"},
    {"amazing", "excited"},
    {"awesome", "excited"},
    /* happy */
    {"great", "happy"},
    {"wonderful", "happy"},
    {"fantastic", "happy"},
    {"yay", "happy"},
    {"love it", "happy"},
    {"lovely", "happy"},
    {"delightful", "happy"},
    {"so glad", "happy"},
    /* proud */
    {"proud", "proud"},
    {"well done", "proud"},
    {"nailed it", "proud"},
    {"great job", "proud"},
    {"impressive", "proud"},
    /* sad */
    {"sad", "sad"},
    {"sorry", "sad"},
    {"unfortunate", "sad"},
    {"terrible", "sad"},
    {"awful", "sad"},
    {"heartbreaking", "sad"},
    {"cried", "sad"},
    {"cry", "sad"},
    /* confused */
    {"confused", "confused"},
    {"what do you mean", "confused"},
    {"don't understand", "confused"},
    {"dont understand", "confused"},
    {"huh", "confused"},
    {"puzzling", "confused"},
    {"unclear", "confused"},
    /* curious */
    {"curious", "curious"},
    {"wonder", "curious"},
    {"what if", "curious"},
    {"how does", "curious"},
    {"why is", "curious"},
    {"tell me more", "curious"},
    /* shy */
    {"shy", "shy"},
    {"embarrassed", "shy"},
    {"blush", "shy"},
    {"awkward", "shy"},
    /* calm */
    {"calm", "calm"},
    {"peaceful", "calm"},
    {"relax", "calm"},
    {"serene", "calm"},
    {"chill", "calm"},
    {"soothing", "calm"},
    /* determined */
    {"determined", "determined"},
    {"will do", "determined"},
    {"focus", "determined"},
    {"let's go", "determined"},
    {"lets go", "determined"},
    {"let's do it", "determined"},
    {"on it", "determined"},
    /* drowsy / sleepy */
    {"drowsy", "drowsy"},
    {"yawning", "drowsy"},
    {"tired", "sleepy"},
    {"sleepy", "sleepy"},
    {"exhausted", "sleepy"},
    {"bedtime", "sleepy"},
};

const char *muse_mood_for_text(const char *text)
{
    char lower[MOOD_LOWER_BUF];
    size_t n;
    size_t i;
    size_t k;

    if (!text || text[0] == '\0') {
        return "speaking";
    }
    n = strlen(text);
    if (n >= MOOD_LOWER_BUF) {
        n = MOOD_LOWER_BUF - 1;
    }
    for (i = 0; i < n; i++) {
        lower[i] = (char)tolower((unsigned char)text[i]);
    }
    lower[n] = '\0';
    for (k = 0; k < sizeof(kMoods) / sizeof(kMoods[0]); k++) {
        if (strstr(lower, kMoods[k].keyword) != NULL) {
            return kMoods[k].mood;
        }
    }
    return "speaking";
}
