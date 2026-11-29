#include "CaesarPlay.hpp"
#include "Common.hpp"
#include "Csar.hpp"
#include "Options.hpp"
#include "Standalone.hpp"

#include <cstring>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace std;

// Set by the build from the CMake project version; fall back for non-CMake builds.
#ifndef CAESAR_VERSION
#define CAESAR_VERSION "unknown"
#endif

// Seconds used by --pad-sustain when it is given without a value. Matches the
// value that was caesar's (incorrect) default before the envelope sentinel was
// settled by disassembly.
static const double DefaultPadSustain = 3.5;

int main(int argc, char* argv[])
{
	Options opts;

	// The player's voice models measure what the command stream cannot: how long
	// a note of length 0 sounds, and how long its track waits for it.
	opts.VoiceModels = &play::voiceModelFactory();
	string outputDir;
	bool haveInput = false;

	if (argc == 1)
	{
		cout << "OVERVIEW: Caesar " << CAESAR_VERSION << endl << endl;
		cout << "USAGE: caesar [options] <inputs>" << endl << endl;
		cout << "OPTIONS:" << endl;
		cout << "\t-p\t\tDo not ignore pan values of stereo samples" << endl;
		cout << "\t-w\t\tShow per-item warning detail (a summary of skipped/" << endl;
		cout << "\t\t\tapproximated content is shown by default)" << endl;
		cout << "\t-o <dir>\tWrite output under <dir> (default: beside each input)" << endl;
		cout << "\t-v, --version\tPrint the version and exit" << endl;
		cout << "\t--pad-sustain[=SECONDS]" << endl;
		cout << "\t\t\tHold notes whose release is 127 open for SECONDS" << endl;
		cout << "\t\t\t(default " << DefaultPadSustain << "). On hardware these stop instantly" << endl;
		cout << "\t\t\tand their audible tail is DSP reverb, which a soundfont" << endl;
		cout << "\t\t\tcannot carry; this fakes that tail by over-holding the" << endl;
		cout << "\t\t\tnote. Inaccurate, but stops such pads sounding cut off" << endl;
		cout << "\t\t\tin players without reverb." << endl;

		return 1;
	}

	int exitCode = 0;

	// Every input of the run, named before the first is converted, so a loose
	// file's output is never written over another input (Standalone.hpp). The
	// options are skipped as the loop below skips them: -o takes a value, the
	// others are bare. (A later option the loop learns that this does not is only
	// reserved as a path no output lands on.)
	OutputClaims claims;

	for (int j = 1; j < argc; ++j)
	{
		if (!strcmp(argv[j], "-o") || !strcmp(argv[j], "--output-dir"))
		{
			++j;
		}
		else if (strcmp(argv[j], "-v") && strcmp(argv[j], "--version") && strcmp(argv[j], "-p") && strcmp(argv[j], "-w")
			&& strcmp(argv[j], "--pad-sustain") && strncmp(argv[j], "--pad-sustain=", 14))
		{
			claims.AddInput(argv[j]);
		}
	}

	// -w is parsed positionally in this same argv loop, so accumulate it here
	// and apply it to each input's own context below; it affects only the
	// inputs that follow it on the command line (unchanged positional
	// semantics). Each input gets a fresh ParseContext inside the loop.
	bool showWarnings = false;

	for (int i = 1; i < argc; ++i)
	{
		if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version"))
		{
			cout << "caesar " << CAESAR_VERSION << endl;

			return 0;
		}
		else if (!strcmp(argv[i], "-p"))
		{
			opts.Pan = true;
		}
		else if (!strcmp(argv[i], "-w"))
		{
			showWarnings = true;
		}
		else if (!strcmp(argv[i], "--pad-sustain"))
		{
			opts.PadSustainSeconds = DefaultPadSustain;
		}
		else if (!strncmp(argv[i], "--pad-sustain=", 14))
		{
			const char* value = argv[i] + 14;

			try
			{
				size_t consumed = 0;
				opts.PadSustainSeconds = stod(value, &consumed);

				if (consumed != strlen(value) || opts.PadSustainSeconds <= 0)
				{
					throw invalid_argument("");
				}
			}
			catch (const exception&)
			{
				cerr << "ERROR\t\t--pad-sustain expects a positive number of seconds, got \"" << value << "\"" << endl;

				return 1;
			}
		}
		else if (!strcmp(argv[i], "-o") || !strcmp(argv[i], "--output-dir"))
		{
			if (i + 1 >= argc)
			{
				cerr << "ERROR\t\t" << argv[i] << " requires a directory argument" << endl;

				return 1;
			}

			outputDir = argv[++i];
		}
		else
		{
			haveInput = true;

			// Scope the parse context to this one input: a fresh ParseContext
			// per input means every input behaves exactly as if it were the
			// only argument on the command line -- no analysis .log rows,
			// dropped/approximated notices, or diagnostic frames survive
			// from an earlier input. (The leaked cerr format flags live on the
			// stream, not the context, so they still carry across inputs; that
			// is unchanged.) -w is applied from the positional accumulator.
			ParseContext ctx;
			ctx.ShowWarnings = showWarnings;

			// Isolate each input: a bad file reports cleanly and the rest
			// still process, instead of aborting the whole run. On failure the
			// context is simply discarded at the end of this iteration, so a
			// partial parse cannot leak into the next input.
			try
			{
				// A file whose magic is a child format's (a loose .bcwav, .bcwar,
				// .bcbnk, .bcseq or .bcgrp) is converted on its own; anything else,
				// an archive or a file that is not one, takes the archive path and
				// is reported by it exactly as before.
				ChildKind child = SniffChild(argv[i]);

				if (child != ChildKind::None)
				{
					if (!ExtractChild(child, argv[i], opts, ctx, outputDir, claims))
					{
						exitCode = 1;
					}
				}
				else
				{
					Csar csar(argv[i], opts, ctx);

					// The archive writes everything under one folder, which is claimed
					// whole: refused when an input of the run lies in it (it would be
					// written over), or an earlier input already wrote there; and a later
					// loose input that would write into it is refused in turn.
					// The archive itself may lie directly in that folder (re-extracted
					// where it sits) when it is a .bcsar: nothing it writes directly in
					// the folder is one (its .log, claimed here as a file; its groups'
					// .bcgrp dumps and their .bcseq/.mid; a nameless child's dump).
					std::filesystem::path archiveFile(argv[i]);
					std::filesystem::path archiveDir = Csar::OutputFolder(argv[i], outputDir);
					claims.ClaimFolder(archiveDir, &archiveFile);
					claims.ClaimFile(archiveDir / (archiveFile.stem().string() + ".log"));

					if (!csar.Extract(outputDir))
					{
						exitCode = 1;
					}
				}
			}
			catch (const exception& e)
			{
				cerr << endl;
				cerr << "ERROR IN\t" << argv[i] << endl;
				cerr << "MESSAGE\t\t" << e.what() << endl;
				cerr << endl;

				exitCode = 1;
			}

			// Report what this input skipped or approximated (shown by default;
			// -w adds the per-item detail). Runs even if the input failed part
			// way, so anything dropped before the failure is still surfaced.
			ctx.FlushNotices(argv[i]);
		}
	}

	if (!haveInput)
	{
		cerr << "ERROR\t\tno input archive given" << endl;

		return 1;
	}

	return exitCode;
}
