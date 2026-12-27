/* sw_words.h -- what Software > Updates and Settings > Updates both say about how updates come: one place, so
 * that the two never say different things.  How things stand comes from `dv-software --say` (sw_pg_updates.c). */
#ifndef SW_WORDS_H
#define SW_WORDS_H
#define W_COMES         "How updates come"
#define W_AUTO          "By themselves"
#define W_AUTO_ON       "A new build is downloaded and installed when it appears"
#define W_AUTO_OFF      "Software tells you about a new build, and waits for Update now"
#define W_PAUSE         "Pause them"
#define W_PAUSE_TEXT    "Nothing is installed by itself meanwhile"
#define W_PAUSED_TEXT   "Until then nothing is installed by itself"
#define W_DAY           "A day"
#define W_WEEK          "A week"
#define W_GOON          "Go on now"
#define W_RESTART       "Restart by itself"
#define W_RESTART_ON    "When an update needs it, nobody uses the computer and nothing is busy"
#define W_RESTART_OFF   "When an update needs a restart, it waits until you say so"
#define W_APPS          "Restart apps right away after an update"            /* auto-update */
#define W_APPS_ON       "A program that was updated starts again at once, with its windows. One with unsaved work waits until it is saved"
#define W_APPS_OFF      "Updated programs take their new version when they next start"
#define W_FILES         "DeviOS's files"
#define W_FILES_NONE    "Not checked yet"
#define W_FILES_TEXT    "Compares every file of DeviOS with the signed list of this build. Your own files are not touched."
#define W_CHECK         "Check now"
#define W_REPAIR        "Repair"
#define W_LOOK          "Look now"
#define W_LOOKING       "Looking for updates"
#define W_LOOKING_TEXT  "Software asks the update server for the newest build."
#define W_NOT_SAVED     "That could not be saved: the disk can't be written right now."
#endif
