// Project Settings > Plugins > SpeechForge.

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "SpeechForgeTypes.h"
#include "SpeechForgeSettings.generated.h"

class USpeechVoiceProfile;

/**
 * Everything the pipeline needs that is not per-line, and that the whole team shares.
 *
 * Signing in is not one of those things — a key is one person's, on one machine, so it lives in
 * Editor Preferences ▸ Automation Forge ▸ SpeechForge and in the OS credential vault.
 * See USpeechForgeEditorSettings.
 */
UCLASS(config = Editor, defaultconfig, meta = (DisplayName = "SpeechForge"))
class SPEECHFORGE_API USpeechForgeSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:

	USpeechForgeSettings();

	virtual FName GetContainerName() const override { return TEXT("Project"); }
	virtual FName GetCategoryName() const override { return TEXT("Automation Forge"); }

	static const USpeechForgeSettings* Get();

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	// ---------------------------------------------------------------------------------------------
	// Provider
	// ---------------------------------------------------------------------------------------------

	/**
	 * Which provider new voices use when they do not name one.
	 *
	 * None on purpose: the core ships no provider, so it names none. Unset, the sole registered
	 * provider is used - a machine with one provider plugin enabled has already made the choice -
	 * and with several registered, generation asks for this to be set rather than guessing, because
	 * providers bill different accounts. See FSpeechForgeModule::ResolveDefaultProviderId.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Provider")
	FName DefaultProviderId = NAME_None;

	/**
	 * Model used when neither the line nor the voice names one.
	 *
	 * The expressive model is the default because inline direction is what makes the Direction field
	 * worth having. A faster, cheaper model is the right choice per bank for barks and system lines
	 * where nobody is listening for a performance.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Provider")
	FString DefaultModelId = TEXT("eleven_v3");

	/** Voice profile used when nothing else resolves one. Mostly useful while prototyping. */
	UPROPERTY(config, EditAnywhere, Category = "Provider")
	TSoftObjectPtr<USpeechVoiceProfile> DefaultVoice;

	/**
	 * What one thousand billed characters costs, for turning estimates into money.
	 *
	 * Zero means estimates report characters only. Nothing can detect this; only the account knows,
	 * and the rate differs by model.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Provider", meta = (ClampMin = 0.0, DisplayName = "Cost Per 1000 Characters"))
	float CostPerThousandCharacters = 0.10f;

	/**
	 * What one minute of converted audio costs, for pricing speech to speech.
	 *
	 * A separate rate because it is a separate meter: a provider may charge per character to
	 * synthesise and per second of audio to convert, so one number cannot answer both. Zero means
	 * conversion estimates report duration only - the same honest default as the character rate,
	 * and for the same reason: only the account knows the number.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Provider", meta = (ClampMin = 0.0, DisplayName = "Cost Per Minute Of Converted Audio"))
	float CostPerMinuteOfAudio = 0.f;

	/** Purely for display alongside an estimate. */
	UPROPERTY(config, EditAnywhere, Category = "Provider")
	FString Currency = TEXT("USD");

	/**
	 * Cap on requests in flight, when set above zero.
	 *
	 * Leave at zero to use whatever the provider reports, which is the right answer: on hosted
	 * services the real limit belongs to the subscription tier, and exceeding it does not error - it
	 * queues. A batch that ignores it appears to work and is simply slow, with nothing in any log to
	 * say why. Set this only to go *below* the provider's number, never above.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Provider", meta = (ClampMin = 0, ClampMax = 64))
	int32 MaxConcurrentRequestsOverride = 0;

	/** Give up on a request after this long. */
	UPROPERTY(config, EditAnywhere, Category = "Provider", meta = (ClampMin = 5, Units = "Seconds"))
	int32 RequestTimeoutSeconds = 120;

	// ---------------------------------------------------------------------------------------------
	// Conversation context
	// ---------------------------------------------------------------------------------------------

	/**
	 * Send the surrounding conversation with each line, not only the one line before it.
	 *
	 * Off by default, and off means exactly the old behaviour: a line that names a predecessor sends
	 * that one line's text and its request id. On, a line sends several lines before it and several
	 * after it (every speaker's, in conversation order), and links to the same speaker's earlier
	 * takes instead of to whoever happened to speak last.
	 *
	 * What it buys, heard rather than assumed (2026-11-13, eleven_v4, two scenes): one speaker stops
	 * drifting in pitch from line to line, and short lines stop sounding cut from another recording.
	 * It only does anything on a model that takes stitching context - see
	 * ISpeechProvider::SupportsStitchingForModel - and it is not part of a line's content hash, so
	 * switching it marks nothing stale.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Conversation Context")
	bool bSendConversationContext = false;

	/** How many lines before this one are sent as context, following each line's predecessor. */
	UPROPERTY(config, EditAnywhere, Category = "Conversation Context",
		meta = (ClampMin = 1, ClampMax = 8, EditCondition = "bSendConversationContext"))
	int32 ContextLinesBefore = 3;

	/** How many lines after this one are sent as context. Zero sends none. */
	UPROPERTY(config, EditAnywhere, Category = "Conversation Context",
		meta = (ClampMin = 0, ClampMax = 8, EditCondition = "bSendConversationContext"))
	int32 ContextLinesAfter = 2;

	/**
	 * How many of the same speaker's earlier takes a line is linked to, newest last. Zero links none.
	 *
	 * Linking is what holds a voice steady across a scene. A provider may refuse a request id it no
	 * longer remembers; set this to zero if regenerating an old scene starts failing on that.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Conversation Context",
		meta = (ClampMin = 0, ClampMax = 3, EditCondition = "bSendConversationContext"))
	int32 ContextLinkedTakes = 3;

	// ---------------------------------------------------------------------------------------------
	// Pipeline
	// ---------------------------------------------------------------------------------------------

	/** Content path new banks, voices and imported sounds are created under. */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline")
	FString OutputContentPath = TEXT("/Game/_Generated/Speech");

	/**
	 * The language the authoring banks are written and recorded in, as a code ("en", "pt-BR").
	 *
	 * An authoring bank carries no language of its own - only its localised siblings do - and a
	 * dub needs to be told what it is translating FROM. Left to the service, detection on a
	 * five-second line guesses, and a wrong guess comes back as fluent nonsense. Stated here once,
	 * it is right for every line.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Localisation")
	FString AuthoringLanguageCode = TEXT("en");

	// Sorted by kind, at the point of generation.
	//
	// A tool that writes every asset it makes into one folder produces something nobody can read
	// after the second run - voices, banks and results in one list, with throwaway test fixtures
	// indistinguishable from real content. Tidying that up by hand does not hold, because the next
	// generation puts it all back; the sort has to live here, where the assets are created.
	FString GetBanksPath()    const { return OutputContentPath / TEXT("Banks"); }
	FString GetVoicesPath()   const { return OutputContentPath / TEXT("Voices"); }
	FString GetSpeakersPath() const { return OutputContentPath / TEXT("Speakers"); }
	FString GetSoundsPath()   const { return OutputContentPath / TEXT("Sounds"); }

	/** Every path above, resolved, as one value a caller can read or report. */
	FSpeechOutputPaths GetOutputPaths() const;

	/**
	 * Point the pipeline at a different content root, and persist it.
	 *
	 * Refuses anything that is not a valid content path under a mounted root, because the failure it
	 * prevents is silent: an unmounted or malformed path produces packages that are created in memory,
	 * never saved, and reported as successes.
	 *
	 * Moves nothing. Banks and sounds already written stay where they are, and a bank keeps working
	 * from wherever it is - this decides where the *next* assets are created.
	 *
	 * @return The resolved structure. On refusal, `Problem` says why and the paths describe what is
	 *         still configured rather than what was asked for.
	 */
	static FSpeechOutputPaths SetOutputRoot(const FString& ContentPath);

	/**
	 * Where downloaded audio lands before import, relative to the project directory.
	 *
	 * Raw responses are kept rather than deleted. Where a provider cannot reproduce a generation from
	 * a seed, this file and the provider's own history are the only two copies that will ever exist,
	 * and only one of them survives the account being closed.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline")
	FString StagingDirectory = TEXT("Saved/SpeechForge");

	/**
	 * Ask providers for this sample rate.
	 *
	 * 48 kHz, which is both what game audio engines want and - measured 2026-08-11, not read off a
	 * pricing page - what a mid-tier ElevenLabs subscription actually allows. **44100 is gated to a
	 * higher tier there and 48000 is not**, which is not a rule anybody would guess and is worth
	 * knowing before paying to lift a limit that is not in the way.
	 *
	 * The rate is still read back off the returned audio and checked rather than assumed, because
	 * that costs nothing and no provider's gating rules are a promise.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline", meta = (ClampMin = 8000, ClampMax = 48000))
	int32 RequestedSampleRate = 48000;

	/**
	 * Refuse to import audio that came back at a different rate than was asked for.
	 *
	 * Leave on. A provider that refuses a gated format outright is easy to handle; one that quietly
	 * substitutes a different rate is not, and the two are indistinguishable from the request side.
	 * Checking the returned bytes is what tells them apart.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline")
	bool bFailOnSampleRateMismatch = true;

	/**
	 * Cross-check the last alignment timestamp against the imported sound's own duration.
	 *
	 * Leave on. The two numbers come from sources that share no code - the provider's JSON and the
	 * engine's decoded asset - so a disagreement catches a resample, an unexpected container, and a
	 * misread alignment variant, all of which otherwise pass every check and produce a plausible
	 * result.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline")
	bool bVerifyAlignmentAgainstDuration = true;

	/** How far the two may disagree before it is reported, in seconds. */
	UPROPERTY(config, EditAnywhere, Category = "Pipeline",
		meta = (ClampMin = 0.001, EditCondition = "bVerifyAlignmentAgainstDuration", Units = "Seconds"))
	float AlignmentDurationToleranceSeconds = 0.05f;

	// ---------------------------------------------------------------------------------------------
	// Queries
	// ---------------------------------------------------------------------------------------------

	/** Absolute path of the staging directory, created on demand. */
	FString GetAbsoluteStagingDirectory() const;
};
