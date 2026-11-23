// Localisation: a sibling bank per language, translated line by line, dubbed take by take.
//
// The shape was decided by the face layer model (FaceForge/GRADUATION.md §4): translating a game
// replaces exactly one thing - the words, and with them the audio and the mouth. Everything else
// joins by line id. A sibling bank preserves the ids untouched, so hashes, takes, face banks and
// dialogue assignment all keep working without learning the word "language".

#include "SpeechForgeSubsystem.h"

#include "ISpeechProvider.h"
#include "ISpeechTranslationProvider.h"
#include "SpeechBank.h"
#include "SpeechForge.h"
#include "SpeechForgeSettings.h"
#include "SpeechImporter.h"
#include "SpeechSpeaker.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "EditorFramework/AssetImportData.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Sound/SoundWave.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

namespace SpeechLocalizationPrivate
{
	/** Same construction as the subsystem's own SaveAsset - file-local there, so repeated here. */
	void SaveAsset(UObject* Asset)
	{
		if (Asset == nullptr)
		{
			return;
		}

		UPackage* Package = Asset->GetOutermost();
		const FString FileName = FPackageName::LongPackageNameToFilename(
			Package->GetName(), FPackageName::GetAssetPackageExtension());

		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		UPackage::SavePackage(Package, Asset, *FileName, Args);
	}

	/** "pt-BR" -> "PT_BR": the suffix a localised bank's asset name carries. */
	FString LanguageSuffix(const FString& LanguageCode)
	{
		FString Suffix = LanguageCode.ToUpper();
		Suffix.ReplaceCharInline(TEXT('-'), TEXT('_'));
		return Suffix;
	}

	/** A language code sane enough to become an asset suffix and an API parameter. */
	bool IsPlausibleLanguageCode(const FString& Code)
	{
		if (Code.Len() < 2 || Code.Len() > 8)
		{
			return false;
		}
		for (const TCHAR Char : Code)
		{
			if (!FChar::IsAlpha(Char) && Char != TEXT('-'))
			{
				return false;
			}
		}
		return true;
	}

	/** Path matching in the registry's style: either form of a path matches the other. */
	bool PathsRefer(const FString& A, const FString& B)
	{
		return !A.IsEmpty() && !B.IsEmpty() && (A.Contains(B) || B.Contains(A));
	}

	/**
	 * How many lines one translation request carries, and how much script around them it sees.
	 * A scene of a dozen lines goes as one request with the whole scene as context; a long bank is
	 * cut into stretches, each seeing a few lines either side of itself.
	 */
	constexpr int32 LinesPerRequest = 12;
	constexpr int32 ContextLinesBefore = 6;
	constexpr int32 ContextLinesAfter = 3;

	/**
	 * Words in a display name that are a rank or a title rather than the name: "Commander Hollis"
	 * protects "Hollis", and "Yes, Commander" still translates. English, because authoring banks
	 * are written in the authoring language and these are its common ones.
	 */
	bool IsTitleWord(const FString& Word)
	{
		static const TCHAR* const Titles[] = {
			TEXT("Mr"), TEXT("Mrs"), TEXT("Ms"), TEXT("Miss"), TEXT("Sir"), TEXT("Lady"), TEXT("Lord"),
			TEXT("Dr"), TEXT("Doctor"), TEXT("Professor"), TEXT("Prof"), TEXT("Captain"), TEXT("Commander"),
			TEXT("Chief"), TEXT("Lieutenant"), TEXT("Sergeant"), TEXT("Major"), TEXT("Colonel"),
			TEXT("General"), TEXT("Admiral"), TEXT("Officer"), TEXT("Agent"), TEXT("Private"),
			TEXT("Corporal"), TEXT("Ensign"), TEXT("Pilot"), TEXT("Engineer"), TEXT("Old"), TEXT("Young"),
		};
		FString Bare = Word;
		Bare.RemoveFromEnd(TEXT("."));
		for (const TCHAR* Title : Titles)
		{
			if (Bare.Equals(Title, ESearchCase::IgnoreCase))
			{
				return true;
			}
		}
		return false;
	}

	/** The first sentence of a speaker's description, or its first 160 characters. */
	FString ShortNote(const FString& Description)
	{
		FString Note = Description.TrimStartAndEnd();
		const int32 Stop = Note.Find(TEXT(". "));
		if (Stop != INDEX_NONE)
		{
			Note.LeftInline(Stop);
		}
		if (Note.Len() > 160)
		{
			Note = Note.Left(157) + TEXT("...");
		}
		return Note.TrimStartAndEnd();
	}

	/** A translation pass cut into requests, run one after another. */
	struct FTranslationPass
	{
		TSharedPtr<ISpeechTranslationProvider> Translator;
		TArray<FSpeechTranslationRequest> Requests;
		TArray<FString> Translations;
		FString DetectedSourceLanguage;
		int32 BilledCharacters = 0;
	};

	/**
	 * Run request Index and everything after it, then call Done once with every translation in
	 * order - or with the first failure, having written nothing. In series, not in parallel: a bank
	 * is a handful of requests, and a rate-limited burst would fail halfway through.
	 */
	void RunTranslationPass(TSharedRef<FTranslationPass> Pass, int32 Index, FOnSpeechTranslated Done)
	{
		if (Index >= Pass->Requests.Num())
		{
			FSpeechTranslationResult All;
			All.bSuccess = true;
			All.Translations = Pass->Translations;
			All.DetectedSourceLanguage = Pass->DetectedSourceLanguage;
			All.BilledCharacters = Pass->BilledCharacters;
			Done(All);
			return;
		}

		const int32 Expected = Pass->Requests[Index].Texts.Num();
		Pass->Translator->Translate(Pass->Requests[Index],
			[Pass, Index, Expected, Done](const FSpeechTranslationResult& Result)
		{
			if (!Result.bSuccess)
			{
				Done(Result);
				return;
			}
			if (Result.Translations.Num() != Expected)
			{
				FSpeechTranslationResult Mismatch;
				Mismatch.Error = FString::Printf(
					TEXT("The translator returned %d translation(s) for %d line(s) in request %d of %d. Nothing was written."),
					Result.Translations.Num(), Expected, Index + 1, Pass->Requests.Num());
				Done(Mismatch);
				return;
			}
			Pass->Translations.Append(Result.Translations);
			Pass->BilledCharacters += Result.BilledCharacters;
			if (Pass->DetectedSourceLanguage.IsEmpty())
			{
				Pass->DetectedSourceLanguage = Result.DetectedSourceLanguage;
			}
			RunTranslationPass(Pass, Index + 1, Done);
		});
	}
}

FString USpeechForgeSubsystem::LocalizeBank(
	const FString& BankPath,
	const FString& TargetLanguage,
	FName TranslationProviderId,
	bool bForce,
	TFunction<void(bool, const FString&)> OnComplete)
{
	using namespace SpeechLocalizationPrivate;

	USpeechBank* SourceBank = Cast<USpeechBank>(LoadSourceAsset(BankPath));
	if (SourceBank == nullptr)
	{
		return FString::Printf(TEXT("No speech bank at '%s'."), *BankPath);
	}

	if (!SourceBank->LanguageCode.IsEmpty())
	{
		return FString::Printf(
			TEXT("'%s' is itself a localised bank (%s). Localise its source bank instead - "
				 "translating a translation compounds every error in it."),
			*SourceBank->GetName(), *SourceBank->LanguageCode);
	}

	if (!IsPlausibleLanguageCode(TargetLanguage))
	{
		return FString::Printf(
			TEXT("'%s' does not look like a language code. Expected something like 'de' or 'pt-BR'."),
			*TargetLanguage);
	}

	FSpeechForgeModule* Module = FSpeechForgeModule::GetPtr();
	const FName ProviderId = TranslationProviderId.IsNone()
		? Module->ResolveDefaultTranslationProviderId()
		: TranslationProviderId;

	TSharedPtr<ISpeechTranslationProvider> Translator = Module->FindTranslationProvider(ProviderId);
	if (!Translator.IsValid())
	{
		return FString::Printf(
			TEXT("No translation provider named '%s'. Registered: %s."),
			*ProviderId.ToString(),
			*FString::JoinBy(Module->GetTranslationProviderIds(), TEXT(", "),
				[](FName Id) { return Id.ToString(); }));
	}

	if (!Translator->HasCredential())
	{
		return FString::Printf(
			TEXT("%s has no API key. Add one on the Keys page or in Project Settings first."),
			*Translator->GetDisplayName());
	}

	// ---------------------------------------------------------------------------------------------
	// The sibling bank, created beside its source on first use.
	// ---------------------------------------------------------------------------------------------

	const FString SourcePackage = SourceBank->GetOutermost()->GetName();
	const FString LocalizedPackage = FPackageName::GetLongPackagePath(SourcePackage)
		/ FString::Printf(TEXT("%s_%s"),
			*FPackageName::GetShortName(SourcePackage), *LanguageSuffix(TargetLanguage));
	const FString LocalizedAssetName = FPackageName::GetShortName(LocalizedPackage);
	const FString LocalizedObjectPath = LocalizedPackage + TEXT(".") + LocalizedAssetName;

	USpeechBank* Localized = LoadObject<USpeechBank>(nullptr, *LocalizedObjectPath);
	const bool bIsNew = (Localized == nullptr);

	if (bIsNew)
	{
		UPackage* Package = CreatePackage(*LocalizedPackage);
		if (Package == nullptr)
		{
			return FString::Printf(TEXT("Could not create package '%s'."), *LocalizedPackage);
		}

		// The class a localisation add-on registered, when one has: a bank that knows which of its
		// lines are dubs and how its faces follow the source. Plain USpeechBank otherwise.
		UClass* BankClass = USpeechBank::StaticClass();
		if (const FSpeechForgeModule* LiveModule = FSpeechForgeModule::GetPtr())
		{
			BankClass = LiveModule->GetLocalizedBankClass();
		}
		Localized = NewObject<USpeechBank>(
			Package, BankClass, *LocalizedAssetName, RF_Public | RF_Standalone | RF_Transactional);
		FAssetRegistryModule::AssetCreated(Localized);
	}

	Localized->Description = SourceBank->Description;
	Localized->Defaults = SourceBank->Defaults;
	Localized->LanguageCode = TargetLanguage;
	Localized->SourceBankPath = SourceBank->GetPathName();

	// ---------------------------------------------------------------------------------------------
	// What needs translating: new lines, lines whose source text moved, or everything on bForce.
	// The rest still has its authoring fields refreshed, so a re-cast speaker follows the source.
	// ---------------------------------------------------------------------------------------------

	TArray<FName> LinesToTranslate;
	TArray<int32> SourceIndices; // where each of LinesToTranslate sits in the source bank

	for (int32 SourceIndex = 0; SourceIndex < SourceBank->Lines.Num(); ++SourceIndex)
	{
		const FSpeechLine& SourceLine = SourceBank->Lines[SourceIndex];
		const FString SourceTextHash = FSpeechLine::ComputeSpokenTextHash(SourceLine.Text);
		FSpeechLine* Target = Localized->FindLineMutable(SourceLine.LineId);

		FSpeechLineSpec Spec;
		Spec.LineId         = SourceLine.LineId;
		Spec.Direction      = SourceLine.Direction;
		Spec.SpeakerId      = SourceLine.SpeakerId;
		Spec.VoiceOverride  = SourceLine.VoiceOverride;
		Spec.ModelOverride  = SourceLine.ModelOverride;
		Spec.SeedOverride   = SourceLine.SeedOverride;
		Spec.PreviousLineId = SourceLine.PreviousLineId;

		if (Target != nullptr && !bForce && Target->TranslatedFromTextHash == SourceTextHash)
		{
			// Current translation; keep its text, follow everything else.
			Spec.Text = Target->Text;
			Localized->AddOrUpdateLine(Spec);
			continue;
		}

		// Placeholder until the translation lands - the source text, so a failed batch leaves a
		// readable bank rather than holes. TranslatedFromTextHash stays behind on purpose: the
		// line keeps reporting itself untranslated until real words arrive.
		Spec.Text = Target != nullptr ? Target->Text : SourceLine.Text;
		Localized->AddOrUpdateLine(Spec);

		LinesToTranslate.Add(SourceLine.LineId);
		SourceIndices.Add(SourceIndex);
	}

	if (LinesToTranslate.Num() == 0)
	{
		Localized->MarkPackageDirty();
		SaveAsset(Localized);

		const FString Summary = FString::Printf(
			TEXT("'%s' is current: all %d line(s) translated against today's source text."),
			*LocalizedAssetName, SourceBank->Lines.Num());
		if (OnComplete) { OnComplete(true, Summary); }
		return FString();
	}

	// ---------------------------------------------------------------------------------------------
	// What the translator is told besides the words. A line on its own is ambiguous in a way its
	// scene is not: sent one by one with no context, "Go on. Breathe it in." came back as Spanish
	// for "take it in" (assimilate it), and "Then we plant the first one for her." lost the planting
	// in Spanish and German, because nothing said "the first one" was a tree. So: the source
	// language stated rather than guessed from four words, the characters, the script around each
	// stretch of lines, and the characters' names fenced off so they come back as written.
	// ---------------------------------------------------------------------------------------------

	const USpeechForgeSettings* Settings = USpeechForgeSettings::Get();
	const FString SourceLanguage = !SourceBank->LanguageCode.IsEmpty()
		? SourceBank->LanguageCode
		: (Settings ? Settings->AuthoringLanguageCode : FString());

	TMap<FName, FString> SpeakerNames;
	TArray<FString> CastNotes;
	TArray<FString> ProtectedTerms;
	for (const FSpeechLine& Line : SourceBank->Lines)
	{
		const FName SpeakerId = Line.SpeakerId.IsNone() ? SourceBank->Defaults.SpeakerId : Line.SpeakerId;
		if (SpeakerId.IsNone() || SpeakerNames.Contains(SpeakerId))
		{
			continue;
		}

		FString DisplayName = SpeakerId.ToString();
		FString Note;
		const FString SpeakerPath = FindSpeakerAssetPath(SpeakerId);
		if (const USpeechSpeaker* Speaker =
			SpeakerPath.IsEmpty() ? nullptr : LoadObject<USpeechSpeaker>(nullptr, *SpeakerPath))
		{
			if (!Speaker->DisplayName.TrimStartAndEnd().IsEmpty())
			{
				DisplayName = Speaker->DisplayName.TrimStartAndEnd();
			}
			Note = ShortNote(Speaker->Description);
		}
		SpeakerNames.Add(SpeakerId, DisplayName);
		CastNotes.Add(Note.IsEmpty() ? DisplayName : FString::Printf(TEXT("%s (%s)"), *DisplayName, *Note));

		ProtectedTerms.AddUnique(DisplayName);
		TArray<FString> Words;
		DisplayName.ParseIntoArrayWS(Words);
		for (const FString& Word : Words)
		{
			if (Word.Len() > 1 && FChar::IsUpper(Word[0]) && !IsTitleWord(Word))
			{
				ProtectedTerms.AddUnique(Word);
			}
		}
	}

	FString ContextHeader =
		TEXT("Video game dialogue, translated to be spoken by voice actors: keep it natural, as these people talk.");
	if (!SourceBank->Description.TrimStartAndEnd().IsEmpty())
	{
		ContextHeader += TEXT(" ") + SourceBank->Description.TrimStartAndEnd();
	}
	if (CastNotes.Num() > 0)
	{
		ContextHeader += TEXT("\nCharacters: ") + FString::Join(CastNotes, TEXT("; ")) + TEXT(".");
	}

	const auto ScriptLine = [&SpeakerNames, SourceBank](int32 Index)
	{
		const FSpeechLine& Line = SourceBank->Lines[Index];
		const FName SpeakerId = Line.SpeakerId.IsNone() ? SourceBank->Defaults.SpeakerId : Line.SpeakerId;
		const FString* Name = SpeakerNames.Find(SpeakerId);
		return FString::Printf(TEXT("%s: %s"), Name ? **Name : TEXT("?"), *Line.Text.TrimStartAndEnd());
	};

	const TSharedRef<FTranslationPass> Pass = MakeShared<FTranslationPass>();
	Pass->Translator = Translator;
	for (int32 First = 0; First < LinesToTranslate.Num(); First += LinesPerRequest)
	{
		const int32 Last = FMath::Min(First + LinesPerRequest, LinesToTranslate.Num()) - 1;

		FSpeechTranslationRequest& Request = Pass->Requests.AddDefaulted_GetRef();
		Request.SourceLanguage = SourceLanguage;
		Request.TargetLanguage = TargetLanguage;
		Request.ProtectedTerms = ProtectedTerms;
		for (int32 Index = First; Index <= Last; ++Index)
		{
			Request.Texts.Add(SourceBank->Lines[SourceIndices[Index]].Text);
		}

		// The scene around this stretch - every line in it, translated or not, by who says it.
		const int32 WindowStart = FMath::Max(0, SourceIndices[First] - ContextLinesBefore);
		const int32 WindowEnd = FMath::Min(SourceBank->Lines.Num() - 1, SourceIndices[Last] + ContextLinesAfter);
		TArray<FString> Script;
		for (int32 Index = WindowStart; Index <= WindowEnd; ++Index)
		{
			Script.Add(ScriptLine(Index));
		}
		Request.Context = ContextHeader + TEXT("\nScript:\n") + FString::Join(Script, TEXT("\n"));
	}

	UE_LOG(LogSpeechForge, Log,
		TEXT("Translating %d line(s) of '%s' from '%s' into '%s' through %s, in %d request(s) with the scene as context..."),
		LinesToTranslate.Num(), *SourceBank->GetName(), SourceLanguage.IsEmpty() ? TEXT("(detect)") : *SourceLanguage,
		*TargetLanguage, *Translator->GetDisplayName(), Pass->Requests.Num());

	// Reloaded by path in the callback rather than captured: an HTTP translator completes frames
	// or seconds later, and a GC pass in between must cost a reload, not a crash.
	const FString SourceObjectPath = SourceBank->GetPathName();

	RunTranslationPass(Pass, 0,
		[this, SourceObjectPath, LocalizedObjectPath, LocalizedAssetName, LinesToTranslate, OnComplete]
		(const FSpeechTranslationResult& Result)
	{
		if (!Result.bSuccess)
		{
			UE_LOG(LogSpeechForge, Error, TEXT("Translating for '%s' failed: %s"),
				*LocalizedAssetName, *Result.Error);
			if (OnComplete) { OnComplete(false, Result.Error); }
			return;
		}

		USpeechBank* SourceBank = LoadObject<USpeechBank>(nullptr, *SourceObjectPath);
		USpeechBank* Localized = LoadObject<USpeechBank>(nullptr, *LocalizedObjectPath);
		if (SourceBank == nullptr || Localized == nullptr)
		{
			if (OnComplete) { OnComplete(false, TEXT("A bank disappeared while its lines translated.")); }
			return;
		}

		if (Result.Translations.Num() != LinesToTranslate.Num())
		{
			const FString Error = FString::Printf(
				TEXT("The translator returned %d translation(s) for %d line(s). Nothing was written."),
				Result.Translations.Num(), LinesToTranslate.Num());
			UE_LOG(LogSpeechForge, Error, TEXT("%s"), *Error);
			if (OnComplete) { OnComplete(false, Error); }
			return;
		}

		int32 Applied = 0;
		for (int32 Index = 0; Index < LinesToTranslate.Num(); ++Index)
		{
			const FSpeechLine* SourceLine = SourceBank->FindLine(LinesToTranslate[Index]);
			FSpeechLine* Target = Localized->FindLineMutable(LinesToTranslate[Index]);
			if (SourceLine == nullptr || Target == nullptr)
			{
				continue;
			}

			Target->Text = Result.Translations[Index];
			Target->TranslatedFromTextHash = FSpeechLine::ComputeSpokenTextHash(SourceLine->Text);
			++Applied;
		}

		Localized->MarkPackageDirty();
		SpeechLocalizationPrivate::SaveAsset(Localized);

		const FString Summary = FString::Printf(
			TEXT("'%s': %d line(s) translated (%d characters billed). Generate the bank to give ")
			TEXT("them voices - same speakers, same casting; the sounds land in a per-language folder."),
			*LocalizedAssetName, Applied, Result.BilledCharacters);

		UE_LOG(LogSpeechForge, Log, TEXT("%s"), *Summary);
		if (OnComplete) { OnComplete(true, Summary); }
	});

	return FString();
}

TArray<FSpeechLocalizationStatus> USpeechForgeSubsystem::GetLocalizationStatus(const FString& BankPath) const
{
	using namespace SpeechLocalizationPrivate;

	TArray<FSpeechLocalizationStatus> Statuses;

	const USpeechBank* SourceBank = Cast<USpeechBank>(LoadSourceAsset(BankPath));
	if (SourceBank == nullptr)
	{
		return Statuses;
	}

	// The siblings are found from the registry's cache; only actual localisations are loaded.
	const FAssetRegistryModule& Registry =
		FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));

	TArray<FAssetData> Banks;
	Registry.Get().GetAssetsByClass(USpeechBank::StaticClass()->GetClassPathName(), Banks, /*bSearchSubClasses=*/true);

	for (const FAssetData& Data : Banks)
	{
		FString TaggedSource;
		Data.GetTagValue(GET_MEMBER_NAME_CHECKED(USpeechBank, SourceBankPath), TaggedSource);
		if (!PathsRefer(TaggedSource, BankPath) && !PathsRefer(TaggedSource, SourceBank->GetPathName()))
		{
			continue;
		}

		const USpeechBank* Localized = Cast<USpeechBank>(Data.GetAsset());
		if (Localized == nullptr)
		{
			continue;
		}

		FSpeechLocalizationStatus Status;
		Status.LanguageCode = Localized->LanguageCode;
		Status.BankPath = Localized->GetPathName();

		for (const FSpeechLine& SourceLine : SourceBank->Lines)
		{
			const FSpeechLine* Target = Localized->FindLine(SourceLine.LineId);
			if (Target == nullptr || Target->TranslatedFromTextHash.IsEmpty())
			{
				++Status.LinesMissing;
				continue;
			}

			const FString SourceTextHash = FSpeechLine::ComputeSpokenTextHash(SourceLine.Text);
			if (Target->TranslatedFromTextHash == SourceTextHash)
			{
				++Status.LinesCurrent;
			}
			else
			{
				++Status.LinesStale;
			}

			if (!Target->Sound.IsNull())
			{
				++Status.LinesWithAudio;
			}
		}

		Statuses.Add(MoveTemp(Status));
	}

	Statuses.Sort([](const FSpeechLocalizationStatus& A, const FSpeechLocalizationStatus& B)
	{
		return A.LanguageCode < B.LanguageCode;
	});
	return Statuses;
}

void USpeechForgeSubsystem::DubLineAudio(
	const FSpeechLineHandle& LocalizedHandle,
	FOnLineConverted OnComplete)
{
	using namespace SpeechLocalizationPrivate;

	const auto Fail = [&OnComplete](const FString& Error)
	{
		UE_LOG(LogSpeechForge, Error, TEXT("%s"), *Error);
		OnComplete(false, Error);
	};

	USpeechBank* LocalizedBank = Cast<USpeechBank>(LoadSourceAsset(LocalizedHandle.AssetPath));
	FSpeechLine* Line = LocalizedBank ? LocalizedBank->FindLineMutable(LocalizedHandle.LineId) : nullptr;
	if (Line == nullptr)
	{
		return Fail(FString::Printf(TEXT("No line at '%s'."), *LocalizedHandle.ToString()));
	}

	if (LocalizedBank->LanguageCode.IsEmpty() || LocalizedBank->SourceBankPath.IsEmpty())
	{
		return Fail(FString::Printf(
			TEXT("'%s' is not a localised bank. Dubbing carries a recording *across languages* - "
				 "for re-voicing in place, Convert is the operation."),
			*LocalizedBank->GetName()));
	}

	USpeechBank* SourceBank = LoadObject<USpeechBank>(nullptr, *LocalizedBank->SourceBankPath);
	const FSpeechLine* SourceLine = SourceBank ? SourceBank->FindLine(LocalizedHandle.LineId) : nullptr;
	if (SourceLine == nullptr)
	{
		return Fail(FString::Printf(
			TEXT("The source bank at '%s' has no line '%s' to dub from."),
			*LocalizedBank->SourceBankPath, *LocalizedHandle.LineId.ToString()));
	}

	// Which version of the source this dub will be of. Taken before the request goes out, because
	// afterwards the answer is whatever the source has become - and the whole point of holding it
	// is to notice when that stops matching.
	const FString SourceLineAudioHash = SourceLine->ImportedAudioHash;

	// The performance to dub: the source line's current sound, traced back to its file on disk -
	// for a recorded line that is the take's own WAV.
	USoundWave* SourceWave = SourceLine->Sound.LoadSynchronous();
	if (SourceWave == nullptr)
	{
		SourceWave = SourceLine->SourceSound.LoadSynchronous();
	}
	if (SourceWave == nullptr)
	{
		return Fail(FString::Printf(
			TEXT("Source line '%s' has no audio to dub. Record or generate it first."),
			*LocalizedHandle.LineId.ToString()));
	}

	FString AbsoluteSource;
#if WITH_EDITORONLY_DATA
	if (SourceWave->AssetImportData)
	{
		AbsoluteSource = SourceWave->AssetImportData->GetFirstFilename();
	}
#endif
	if (AbsoluteSource.IsEmpty() || !FPaths::FileExists(AbsoluteSource))
	{
		return Fail(FString::Printf(
			TEXT("'%s' has no source file on disk any more, so there is nothing to send."),
			*SourceWave->GetName()));
	}

	// The provider comes from the line's own casting, exactly as conversion does, so the account
	// spent is the account the speaker was cast on.
	const FSpeechVoiceResolution Resolution = ResolveVoice(LocalizedHandle);
	TSharedPtr<ISpeechProvider> Provider = FindProvider(
		Resolution.IsValid() ? Resolution.ProviderId : FSpeechForgeModule::GetPtr()->ResolveDefaultProviderId());
	if (!Provider.IsValid())
	{
		return Fail(TEXT("No speech provider is registered to dub through."));
	}

	if (!Provider->GetCaps().bSupportsDubbing)
	{
		return Fail(FString::Printf(
			TEXT("%s cannot dub a recording across languages. The line can still be generated as "
				 "TTS from its translated text."),
			*Provider->GetDisplayName()));
	}

	const USpeechForgeSettings* Settings = USpeechForgeSettings::Get();
	const FString Staging = Settings ? Settings->GetAbsoluteStagingDirectory() : FPaths::ProjectSavedDir();

	FSpeechDubbingRequest Request;
	Request.AbsoluteSourcePath = AbsoluteSource;
	// The authoring bank carries no language; the project setting says what it is. Left empty the
	// service would guess from five seconds of audio, and a wrong guess dubs fluent nonsense.
	Request.SourceLanguage = SourceBank->LanguageCode.IsEmpty()
		? (Settings ? Settings->AuthoringLanguageCode : FString())
		: SourceBank->LanguageCode;
	Request.TargetLanguage = LocalizedBank->LanguageCode;
	Request.AbsoluteOutputPath = Staging /
		FString::Printf(TEXT("%s_dubbed_%s_%s.mp3"),
			*FSpeechImporter::SanitizeAssetName(LocalizedHandle.LineId.ToString()),
			*LanguageSuffix(LocalizedBank->LanguageCode),
			*FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));

	const FString SourceHash = FSpeechImporter::HashFile(AbsoluteSource);
	const FString TargetLanguage = LocalizedBank->LanguageCode;
	const TWeakObjectPtr<USoundWave> SourceAsset = SourceWave;

	UE_LOG(LogSpeechForge, Log, TEXT("Dubbing '%s' into '%s'... (billed by the minute; this takes a while)"),
		*LocalizedHandle.LineId.ToString(), *TargetLanguage);

	Provider->DubSpeech(Request,
		[this, LocalizedHandle, SourceHash, SourceLineAudioHash, TargetLanguage, SourceAsset,
		 Resolution, OnComplete]
		(const FSpeechSynthesisResult& Result)
	{
		USpeechBank* LocalizedBank = Cast<USpeechBank>(LoadSourceAsset(LocalizedHandle.AssetPath));
		FSpeechLine* Line = LocalizedBank ? LocalizedBank->FindLineMutable(LocalizedHandle.LineId) : nullptr;
		if (Line == nullptr)
		{
			OnComplete(false, TEXT("The line disappeared while its audio was dubbed."));
			return;
		}

		if (!Result.bSuccess)
		{
			Line->LastError = Result.Error;
			LocalizedBank->MarkPackageDirty();
			UE_LOG(LogSpeechForge, Error, TEXT("Dubbing '%s' failed: %s"),
				*LocalizedHandle.LineId.ToString(), *Result.Error);
			OnComplete(false, Result.Error);
			return;
		}

		const USpeechForgeSettings* Settings = USpeechForgeSettings::Get();
		FString SoundsPath = Settings ? Settings->GetSoundsPath() : TEXT("/Game/_Generated/Speech/Sounds");
		SoundsPath = SoundsPath / LanguageSuffix(TargetLanguage);

		FSpeechImportRequest Import;
		Import.AbsoluteAudioPath = Result.AbsoluteAudioPath;
		Import.DestinationPackagePath = SoundsPath;
		Import.AssetName = FSpeechImporter::SanitizeAssetName(
			FString::Printf(TEXT("SW_Dubbed_%s"), *LocalizedHandle.LineId.ToString()));
		Import.LineId = Line->LineId;
		Import.SpeakerId = Line->SpeakerId;
		Import.SourceAssetPath = LocalizedHandle.AssetPath;
		Import.bVerifyDuration = false;

		const FSpeechImportResult Imported = FSpeechImporter::Import(Import);
		if (!Imported.bSuccess)
		{
			Line->LastError = Imported.Error;
			LocalizedBank->MarkPackageDirty();
			OnComplete(false, Imported.Error);
			return;
		}

		// A dub is a performance wearing another language: it graduates as a recording, exactly
		// like a conversion, and the pipeline must never overwrite it with TTS.
		if (Line->GeneratedSound.IsNull() && !Line->Sound.IsNull() &&
			Line->Origin == ESpeechLineOrigin::Generated)
		{
			Line->GeneratedSound = Line->Sound;
		}

		Line->Sound = Imported.Sound;
		Line->Origin = ESpeechLineOrigin::Recorded;
		Line->Status = ESpeechLineStatus::Generated;
		Line->SourceSound = SourceAsset.Get();
		Line->SourceAudioHash = SourceHash;
		Line->ImportedAudioHash = Imported.AudioHash;

		// Which recording in the source language this is a dub of. The one fact that lets the line
		// notice, later, that the scene has moved on without it - a second take chosen in English
		// leaves this dub speaking the first one, and nothing else on the line can tell.
		Line->DubbedFromAudioHash = SourceLineAudioHash;
		Line->GeneratedAt = FDateTime::UtcNow();
		Line->ProviderRequestId = Result.RequestId;
		Line->LastError.Reset();

		// No character timings: a dub returns none, and the source's described other words. The
		// words themselves, as the service transcribed its own dub, are kept when it gave them -
		// the one way to see what a dub says without listening.
		Line->Alignment = FSpeechAlignment();
		Line->Alignment.Text = Result.Alignment.Text;
		Line->Alignment.DurationSeconds = Imported.ImportedDurationSeconds;

		// Deliberately NOT marked as speaking this line's text. The dub's words are the dubbing
		// service's own translation, which nobody has verified against the text translation shown
		// as subtitles - so the line reports words-unverified, which is the honest state and the
		// prompt for a human to listen once.
		Line->SpokenTextHash.Reset();
		Line->AudioCheckedAt = FDateTime();

		// The standard conversion hash - source and resolved voice - because that is exactly what
		// the staleness check recomputes for any line with a SourceSound, and a hash in a private
		// format reads as stale forever. The language is not in it and need not be: a line lives
		// in one language's bank for life. The voice is spurious for a dub (the voice is the
		// source's own), so a re-cast marks a dub stale - a harmless false positive, where the
		// alternative was a permanent one.
		Line->ContentHash = FSpeechLine::ComputeConversionHash(SourceHash, Resolution);

		LocalizedBank->MarkPackageDirty();
		SpeechLocalizationPrivate::SaveAsset(LocalizedBank);

		const FString Message = FString::Printf(
			TEXT("'%s' dubbed into '%s': %s (%.2fs).%s Listen once - the dub's wording is the ")
			TEXT("service's own translation, not necessarily the subtitle's."),
			*LocalizedHandle.LineId.ToString(), *TargetLanguage,
			*Imported.Sound.ToString(), Imported.ImportedDurationSeconds,
			Result.Alignment.Text.IsEmpty()
				? TEXT("")
				: *FString::Printf(TEXT(" It says: \"%s\"."), *Result.Alignment.Text));

		UE_LOG(LogSpeechForge, Log, TEXT("%s"), *Message);
		OnComplete(true, Message);
	});
}
