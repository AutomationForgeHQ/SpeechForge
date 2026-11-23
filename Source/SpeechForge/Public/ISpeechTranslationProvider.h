// What any text translation service has to be able to do.

#pragma once

#include "CoreMinimal.h"

/**
 * One batch of texts to translate, fully resolved.
 *
 * A batch rather than a string, because the callers are banks: a localisation pass translates a
 * scene's worth of lines in one call, and per-line round trips would turn a two-second job into a
 * minute of rate limiting. The batch shares one Context, so a caller groups lines that belong
 * together (a stretch of one scene) and gives that stretch's script as the context.
 */
struct FSpeechTranslationRequest
{
	/**
	 * The strings to translate, in an order the result must preserve. Spoken words only: a
	 * bracketed delivery tag inside a text ("[laughs]") is speech markup, not words, and a provider
	 * must hand it back exactly as it was sent, in place.
	 */
	TArray<FString> Texts;

	/**
	 * BCP-47-ish code of the source ("en"). Empty lets the service detect it - which on a line of
	 * four words is a guess, so callers that know the language say it.
	 */
	FString SourceLanguage;

	/** BCP-47-ish code of the target ("de", "pt-BR"). Never empty. */
	FString TargetLanguage;

	/**
	 * Untranslated context that steers word choice: what the scene is, who is in it, and the
	 * surrounding script. A dialogue line alone is ambiguous in a way the scene is not - "Breathe
	 * it in" is about air only once you know they just stepped outside, and "plant the first one"
	 * needs the trees two lines up. Services that cannot use it ignore it; none of it is billed.
	 */
	FString Context;

	/**
	 * Words that must come back verbatim wherever they occur in a text: character names, call
	 * signs. A provider that can fence words off from translation does; one that cannot may ignore
	 * this, and the words are then at the service's mercy.
	 */
	TArray<FString> ProtectedTerms;
};

/** What came back. Translations align with the request's Texts by index. */
struct FSpeechTranslationResult
{
	bool bSuccess = false;

	TArray<FString> Translations;

	/** What the service decided the source language was, when it had to guess. */
	FString DetectedSourceLanguage;

	/** What this actually cost, in the service's billing unit (characters), as reported. */
	int32 BilledCharacters = 0;

	FString Error;
};

using FOnSpeechTranslated = TFunction<void(const FSpeechTranslationResult&)>;

/**
 * A text translation service.
 *
 * The seam localisation goes through, mirroring ISpeechProvider: anything vendor-specific - REST
 * shapes, language code spellings, formality flags - stays behind this line. Registered on
 * FSpeechForgeModule exactly the way speech providers are, and for the same module-ordering reason.
 *
 * Every call completes on the game thread.
 */
class SPEECHFORGE_API ISpeechTranslationProvider
{
public:

	virtual ~ISpeechTranslationProvider() = default;

	/** Stable identifier used in settings and tool calls, e.g. "DeepL". */
	virtual FName GetProviderId() const = 0;

	virtual FString GetDisplayName() const = 0;

	/** Service name this provider's secret is stored under in the credential vault. Empty = keyless. */
	virtual FString GetCredentialServiceName() const = 0;

	/** True when a usable credential is available, or none is needed. */
	virtual bool HasCredential() const = 0;

	/** Where a person signs up for a key, shown beside the field that asks for one. */
	virtual FString GetCredentialHelpUrl() const { return FString(); }

	/**
	 * The target language codes this translator accepts, in the pipeline's own dialect ("de",
	 * "pt-BR"). A surface offers exactly these; a tool call is still free to pass any code.
	 * Empty means the provider does not publish a list, and a surface falls back to free entry.
	 */
	virtual TArray<FString> GetTargetLanguages() const { return {}; }

	/** Translate one batch. Billed per character the moment it is sent. */
	virtual void Translate(const FSpeechTranslationRequest& Request, FOnSpeechTranslated OnComplete) = 0;
};
