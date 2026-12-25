/* kit_os.h -- what the keeper runs of the kit for the project "devios" (keeper.h, CHANGING DeviOS).
 * `/usr/bin/appkit devios WORD ...` (apps/appkit/src.h has all of it), started by the keeper as a job, never by the window.  Lines
 * come out, the last one is "result ok ..." or "result failed WHY" (one plain sentence).  Lines nobody knows are passed on or skipped.
 *
 *   open | change new NAME | change N | write FILE FROM | changes | parts [FILE] | find KIND WORD FOLDER MOST | back N --marks | bring
 *   build     lines "progress PCT TEXT", "part PATH same|new|failed WHY", "error FILE:LINE: .."; result ok build=B (B rises with every build)
 *   try PART | look PART [--step STEP]..
 *
 * WHAT THE KEEPER NEEDS BEYOND THAT: the last good build in a form that can be put in, so that it can find out by itself what an offer
 * touches.  It does not take the window's word for any of it, and works KIND and FLAGS out once more from PATH and the sources:
 *   built     result ok build=B, and before it
 *             base BUILDID ABI                  the id of the DeviOS whose source it is, and the ABI (16 hex) the parts were built for
 *             with N                            each change that is in it
 *             source FILE                       each source that is different from DeviOS's
 *             object FILE same|new              each PROTECTING source (own.h) that is in a part below: is the object made of it DeviOS's?
 *             file KIND FLAGS PATH OUT          each part that is different: numbers OWN_*, OWN_F_*; PATH where it lies ("core"); OUT the built
 *                                               file, absolute, below the project.  Of the core also "patch to|back OUT" when dvpatch made both
 *             words PATH WORDS                  "the taskbar and Start"
 *             result failed ...                 the source was changed after the last good build, or there is none
 * After `back N` the window or the keeper calls build again: nothing else is special about taking a change back. */
#ifndef KIT_OS_H
#define KIT_OS_H
#define KIT "/usr/bin/appkit"
#define KIT_OS "devios"
#endif
