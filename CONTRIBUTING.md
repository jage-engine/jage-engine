# Taking part in JAGE

Thank you for wanting to help. The most useful thing you can send is a good report. This page says how, and how somebody becomes a contributor.

Read the [build download list](docs/licensing/downloads.md) before configuring. Check the [file credits](docs/licensing/credits.md) before changing pictures or binary fixtures.

## What belongs here

We develop the engine, editor, command line, C# API, templates, tests and manual in this repository.

Use a separate module repository for each of these projects.

- Servers for very large worlds and tools that run many worlds in parallel for training
- The character generator and sample games
- Console ports and connections to shops and platforms
- Tools for operating a company's servers

The manual explains how to add a module to the engine in [Modules](docs/manual/01-building-and-cli.md#modules).

## Report a bug or request a feature

Open an issue. A form asks for what we need:

- the version, as `jage version` prints it, or the commit you built
- your system
- the steps that show it
- the smallest project that shows it, because we fix fastest what we can start ourselves
- the messages from the console or the terminal

For a feature request, tell us first what your game needs to do and then how it could look.

Security problems do not belong in an issue. [SECURITY.md](SECURITY.md) says where to write.

## Why pull requests are closed to outsiders

We test every change on every system we support. Reviewing and testing an unsolicited pull request often takes more time than writing the change ourselves. So only contributors we invited can open a pull request. They open it here, and we merge accepted changes here.

You can attach a patch to an issue as a suggestion. We read it as part of the report. If we want to use it as it is, we ask for your consent to the [contributor license agreement](CONTRIBUTOR-AGREEMENT.md) first. Whoever sends a patch answers for it and can explain every line of it, whatever tool wrote it.

## How a version is made

SilentFuture sets a tag such as `v0.2.0` on `main`. GitHub then builds the engine for Mac, Windows and Linux, starts each file once, signs the one for the Mac, has Apple check it and publishes the release. Nobody builds or changes these files by hand. Before the tag we let the same workflow run without a release and try its files. [How a release is made](docs/manual/01-building-and-cli.md#how-a-release-is-made) describes the steps, and you can run them on your own machine.

What changed for people who make games goes into `docs/releases/<version>.md`, the text of the release.

## About AI tools

We use AI tools ourselves, and you may too. The bar is the same for everybody, and it is the same for our own work:

- **Understood.** You can say why the change is right and what else it touches.
- **Tested.** You ran it and say on which system.
- **Small.** It holds what the bug or the feature needs and nothing around it.
- **One subject.** Two bugs are two issues.

We close reports and patches that nobody checked before sending them, without a long answer. A report about a bug that you did not see yourself is one of those.

## Become a contributor

We invite people whose reports are good again and again. You do not have to apply. With the invitation comes the [contributor license agreement](CONTRIBUTOR-AGREEMENT.md): your work stays yours, everybody may use it under the Apache License, and SilentFuture may also use your code under other licenses. If your employer owns what you write, your employer has to agree.

Send only work that you wrote or may pass on. Do not copy code from another engine, whether its source is open to read or not, and do not write code from reading it. Do not send anything you know under a confidentiality agreement, such as the documents of a console maker.

## Make a change as a contributor

A large change, such as a new part of the engine, a new library or another file format, begins as an issue, so that we agree on it before you spend your time.

1. Make a branch and build the engine as the [README](README.md) shows.
2. Change the code, its test and its manual page in one commit.
3. Run the tests of the part you touched. For physics on a Mac: `ctest --preset macos-clang -R '^physics\.'`.
4. Run the quick checks below.
5. Open the pull request and fill in the form.

```sh
python3 tools/gates/style_lint.py
python3 tools/gates/manual_coverage.py
python3 tools/gates/console_terms.py
python3 tools/gates/fp_policy.py build/macos-clang
python3 tools/gates/precision_policy.py
python3 tools/gates/docs_current.py build/macos-clang/cli/jage
```

GitHub then builds your pull request on Linux, macOS and Windows and runs the tests of the engine's core. When a test fails, the summary page of the run names it with what it said. A maintainer reads your change and puts it on `main` once everything is green. GitHub refuses a commit there that is not.

Before each version GitHub runs the rest: the tests that draw or build whole games, the sanitizers, the fuzz tests and the second Windows compiler. What turns red there is repaired before the version goes out. The manual says [what runs when](docs/manual/01-building-and-cli.md#how-a-change-gets-in).

What we look at:

- A bug fix comes with a test that fails without your change.
- A new feature works on every system the engine runs on, or says why not.
- Code reports a failure by its return value. The engine has no exceptions and no run-time type information.
- Loading never stops the picture. Reading, decoding and compiling happen in the background.
- The simulation gives the same result on every machine.
- Comments are short and say what the code cannot say.
- Text is in English.

[AGENTS.md](AGENTS.md) lists these rules in full. It is written for coding agents and is just as good for people.

## Be kind

Talk about the work, not about the person. We remove comments that insult or threaten somebody, and we close the door to people who go on with it. If something happens to you here, write to support@jage.io.
