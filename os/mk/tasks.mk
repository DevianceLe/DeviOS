# mk/tasks.mk -- the package app-tasks: dv-tasks, the Task Manager (user/tasks/, tasks.h says which file does what), on
# the toolkit.  `make dv-tasks` on the PC; build.dv's step `tasks` makes the same.
TASKS_SRCS = $(addprefix user/tasks/,tasks t_sample t_link t_progs t_perf t_start)
TASKS_CFLAGS = $(DVUI_CFLAGS)
TASKS_HDRS = $(DVUI_HDRS) user/tasks/tasks.h
TASKS_OBJS = $(addprefix build/tasks/,$(addsuffix .o,$(notdir $(TASKS_SRCS))))
$(call compile,tasks,$(TASKS_SRCS),TASKS)
$(call program,dv-tasks,$(TASKS_OBJS) $(DVUI_OBJS))
dv-tasks: build/apps/dv-tasks
.PHONY: dv-tasks
