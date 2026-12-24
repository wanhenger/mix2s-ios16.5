#ifndef POLARIS_JOIN_RESPONSE_H
#define POLARIS_JOIN_RESPONSE_H

enum { ANSWER_NONE, ANSWER_AUTHENTICATED, ANSWER_ASSOCIATED, ANSWER_REFUSED,
    ANSWER_GONE, ANSWER_SAE_COMMIT, ANSWER_SAE_CONFIRM };

/* Call while holding the same lock used to begin a transaction. A reply from
 * the previous transaction cannot complete the new one. A disconnect always
 * terminates the wait, including after a successful response. */
static inline bool
polaris_join_response_matches(int expected, int current_answer, int response, int answer)
{
	return answer == ANSWER_GONE ||
	    (current_answer == ANSWER_NONE && expected != ANSWER_NONE && response == expected &&
	     (answer == expected || answer == ANSWER_REFUSED));
}

#endif
