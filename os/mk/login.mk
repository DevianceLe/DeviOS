# mk/login.mk -- dv-login, the sign-in screen's painter, and its --lock, --signout, --switch (user/login/; package
# pkg-login; docs/accounts.md).  The sign-in screen itself is dv-compositor's (user/comp/lock.c).  It
# links DeviOS's own browser engine (user/browser/, the fetcher and TLS) for the web page of login.idle_url.
# `make dv-login` on the PC; build.dv's step `login` in the OS.
LOGIN_ALL = $(addprefix user/login/,dv_login login_bg login_auth login_pic login_ask accounts) \
            $(addprefix user/browser/,browser_page html css layout layout_paint) \
            $(TOOLKIT_SRCS) $(FETCH_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
LOGIN_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -Ikernel -Iuser/include -Iuser/login
LOGIN_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h user/login/*.h)
LOGIN_OBJS = $(addprefix build/login/,$(addsuffix .o,$(notdir $(LOGIN_ALL))))
$(call compile,login,$(LOGIN_ALL),LOGIN)
$(call program,dv-login,$(LOGIN_OBJS))
dv-login: build/apps/dv-login
.PHONY: dv-login
