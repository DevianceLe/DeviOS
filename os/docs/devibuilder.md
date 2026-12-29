# DeviBuilder

**Say what you want, and it makes the app.** DeviBuilder is a program in DeviOS. You write a wish in plain words, your own language model writes
the code, and DeviOS's own compiler builds it, on the same computer. Then the app is there: you can use it, change it with another sentence, and
put it into the Start menu. This page is for its users; the parts for developers are linked at the end.

![DeviBuilder at the left, the piano it made at the right](pictures/devibuilder-piano.png)

*A real run: a language model wrote this piano from the sentence in the next picture. The model itself ran on another computer.*

DeviBuilder has no model of its own. You need [a server with one](#connect-your-own-language-model); without it DeviBuilder does nothing.

## Make an app

1. Open DeviBuilder from the Start menu.
2. Write what you want, for example: *Make me a tiny piano with one octave. I play it with the mouse and the letter keys, and a key lights up while
   it sounds.*
3. A small window asks whether it may make a new app. Click yes.
4. Wait. It writes the source, builds it, mends what the compiler complains about, and tries the app out of sight: it clicks, types and looks at the
   result.
5. The app opens. Write what should be different, or *Put it into the Start menu, please.*

![DeviBuilder at work: the wish, its steps, and "Writing main.c, 102 lines"](pictures/devibuilder-works.png)

The piano took about two minutes. How long yours takes, and how good it gets, depends on your model and on the wish.

- The list at the left has your projects. Below the open one are its source files: click one to read it.
- Each app is a folder in `/home/user/Projects`, with its source in C or Python. The last ten builds that worked are kept, and *go back to the build
  before* is a wish too.
- While it works you can write to it, or press **Stop**.
- **New session** begins a new talk. The project stays.
- **Several sessions side by side:** up to eight talks work at once, each on its own project. A row over the talk shows them: at work, waiting
  for your click, waiting for its turn at the model, or done. `×` closes one; the next start opens them all again. How many questions go to your
  model at once is `parallel` in `chat.conf` (below). Details: [keeper.md](keeper.md#several-sessions-side-by-side).

It also helps with the computer: *What is slowing my computer down?* or *Free some disk space*. And it compiles things for you: *compile
~/src/hello.c and run it* builds it with `dv-build` and shows the result ([compile-on-devios.md](compile-on-devios.md)).

## What needs your click

![DeviBuilder asks before it puts the piano into the Start menu](pictures/devibuilder-asks.png)

The model can ask. Only you can say yes. The question comes in a window of its own, with plain words on top and exactly what will be done below.
Only a mouse click on a card that lies in plain sight counts; no key does.

| It does this by itself | It asks first |
|---|---|
| write, build, try and start the app you are working on | make a new app, put it into the Start menu or take it out |
| look things up: the system log, running programs, disk space, folders, text files | let an app use the internet |
| | install, remove or update programs |
| | write or delete a file outside the project (it keeps a copy) |
| | change the volume, the brightness or the power plan; start, close or end a program |
| | run a command, compile and run a program, restart, shut down |
| | change DeviOS itself |

What it looks up goes to your model. It stays out of the places where passwords and keys are kept. **What DeviBuilder did**, at the bottom left,
lists every action.

## The fence

Nobody has read the code of a new app. So each one runs behind a fence in the kernel, also when it starts from the Start menu:

- It writes only in its own folders and sees none of your files.
- It has no internet until you allow it for this app. Your own computer and your home network stay closed even then.
- It cannot open DeviOS's other programs or take pictures of the screen.
- It gets at most 512 MB of memory and 48 processes, and its files may grow by 256 MB in one run.

The compiler that builds the app stands behind the same fence. So does DeviBuilder's own window: the part that asks you is a second, separate
program. [fence.md](fence.md) has the whole list.

## Full mode

In Full mode DeviBuilder does everything **without asking**. It is off after every install. To turn it on, click **Full mode** at the bottom left of
DeviBuilder: a window of its own opens, and one click there does it. Off goes the same way, or with one click in the red row that stands over the talk
while it is on.

**Leave it off unless you can live with a broken system.** Commands then run as the administrator, with no fence around them. Three things are meant to
stay shut even then, and so is the record of what it did:

- erasing, formatting and partitioning drives,
- the keys for updates and packages,
- saved passwords and sign-ins.

This stops mistakes and plain requests. It is not a wall: a command that hides what it does can get past it. Apps stay behind their fence in Full mode
too, but they get the internet without your click.

## Connect your own language model

You need a server in your network that speaks the usual chat completions interface over plain HTTP, such as llama.cpp's server, and a model that can
call tools. A long context helps: a request was 32 KB at the start of the piano and over 100 KB at its end. If the model can see pictures, it also gets
pictures of the app it is trying.

Write the server's address into `/etc/devios/chat.conf`, as root, one `key=value` a line:

```
host=10.0.2.2
port=8000
model=my model
```

- `host`: the address of the computer with the server, as four numbers. `10.0.2.2` is right when DeviOS runs in QEMU and the server on the same PC.
  For a real PC it is the server's address in your network.
- `port`: the server's port. Write it: without the line DeviBuilder takes 4000.
- `model`: the name the server knows it by. Leave it out to take the one the server has loaded.
- `parallel`: how many questions of several sessions go to the server at once, 1 to 8 (4 when the line is missing). The others wait their turn.

The file is read again for every question, so a change needs no restart. It is the same for every account. The Help chat uses
the same file. What you write and what DeviBuilder looks up travels to that server without encryption, so keep it in your own network.

## Its limits

- **It is as good as your model.** An app can have mistakes, and the model can say that something works when it does not. Try it yourself.
- It makes small apps: one window, or a Python program without one. The internet in an app is for fetching data only.
- **Changing DeviOS itself** (the taskbar, a program, even the kernel) needs DeviOS's source on the drive, in the package `src`. The image you build from
  this repository does not have it, so this part does not work there. How it works is in [self-kit.md](self-kit.md) and [keeper.md](keeper.md): each change
  is tried, you keep it or not, and Recovery can undo all of DeviBuilder's changes to DeviOS ([recovery.md](recovery.md)).
- Everything it keeps is gone after a restart when you started the image with `snapshot=on`. [Install DeviOS](installing.md) to keep your apps.

## For developers

| | |
|---|---|
| [appkit.md](appkit.md) | the kit that builds and tries the apps; it works without DeviBuilder: `appkit new`, `appkit build`, `appkit run` |
| [the kit's guide](../apps/appkit/guide.md) | what an app looks like: the text the model gets |
| [actions.md](actions.md) | the actions and their cards |
| [keeper.md](keeper.md) | the two programs, changes of DeviOS, Full mode |
| [fence.md](fence.md) | the fence |
