#include "log.h"
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <SimpleIni.h>
#include <vector>
#include <map>
#include <algorithm>
#include <atomic>
#include <string>

namespace TradeInGems
{
    /**
     * MASTER DATA: Fixed currency value for gems.
     */
    const std::map<RE::FormID, int32_t> GemValues = {
        { 0x63B42, 50 }, { 0x63B43, 100 }, { 0x63B44, 150 },
        { 0x63B45, 200 }, { 0x63B46, 300 }, { 0x63B47, 500 },
        { 0x6851E, 100 }, { 0x6851F, 180 }, { 0x68520, 300 },
        { 0x68521, 400 }, { 0x68522, 600 }, { 0x68523, 1000 }
    };

    inline std::atomic<bool> g_modEnabled{ true };
    inline std::atomic<int32_t> g_ghostGoldAdded{ 0 };
    inline std::atomic<uint32_t> g_toggleKey{ 0x0D }; // Default: equals key

    /**
     * CONFIGURATION: Loads settings from the .ini file.
     */
    void LoadSettings() {
        CSimpleIniA ini;
        ini.SetUnicode();

        const auto path = L"Data/SKSE/Plugins/TradeInGems/TradeInGems.ini";
        SI_Error rc = ini.LoadFile(path);

        if (rc < 0) {
            SKSE::log::warn("Could not find TradeInGems.ini. Using default settings.");
            return;
        }

        g_modEnabled.store(ini.GetBoolValue("Settings", "bEnabled", true));
        g_toggleKey.store(static_cast<uint32_t>(ini.GetLongValue("Settings", "uToggleKey", 0x0D)));

        SKSE::log::info("Settings loaded: Enabled={}, ToggleKey=0x{:X}", g_modEnabled.load(), g_toggleKey.load());
    }

    /**
     * MATH: Calculates value based on Speechcraft.
     */
    int32_t GetMeanGemPrice(RE::TESBoundObject* a_item) {
        if (!a_item) return 0;
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return a_item->GetGoldValue();

        auto avOwner = player->As<RE::ActorValueOwner>();
        float speech = avOwner ? avOwner->GetActorValue(RE::ActorValue::kSpeech) : 0.0f;
        speech = std::min(speech, 100.0f);

        float meanMult = 2.65f - ((speech / 100.0f) * 0.65f);
        return static_cast<int32_t>((float)GemValues.at(a_item->GetFormID()) / meanMult);
    }

    /**
     * INVENTORY MATH: Sums the total 'Ghost Gold' value of all gems currently held.
     */
    int32_t GetTotalGemWealth() {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return 0;

        int32_t total = 0;
        auto inv = player->GetInventory();
        for (auto& [item, data] : inv) {
            if (item && GemValues.contains(item->GetFormID())) {
                total += (GetMeanGemPrice(item) * data.first);
            }
        }
        return total;
    }

    /**
     * VISIBILITY TOGGLE: Sets gems to Non-Playable so they disappear from the Barter menu.
     */
    void SetGemsHidden(bool a_hide) {
        constexpr uint32_t kNonPlayable = 0x00000004;
        for (auto& [formID, baseValue] : GemValues) {
            auto gem = RE::TESForm::LookupByID<RE::TESForm>(formID);
            if (gem) {
                if (a_hide) {
                    gem->formFlags |= kNonPlayable;
                }
                else {
                    gem->formFlags &= ~kNonPlayable;
                }
            }
        }
    }

    /**
     * INJECTION: Temporarily gives the player gold for their gems.
     */
    void Inject() {
        if (!g_modEnabled.load() || g_ghostGoldAdded.load() > 0) return;

        auto player = RE::PlayerCharacter::GetSingleton();
        int32_t wealth = GetTotalGemWealth();

        if (player && wealth > 0) {
            SetGemsHidden(true);
            auto goldForm = RE::TESForm::LookupByID<RE::TESBoundObject>(0x0000000F);
            player->AddObjectToContainer(goldForm, nullptr, wealth, nullptr);
            g_ghostGoldAdded.store(wealth);
        }
    }

    /**
     * SETTLEMENT: Calculates gold spent and removes the appropriate amount of gems with batched notifications.
     */
    void Settle() {
        auto player = RE::PlayerCharacter::GetSingleton();
        int32_t ghost = g_ghostGoldAdded.load();
        g_ghostGoldAdded.store(0);

        SetGemsHidden(false);

        if (!player || ghost <= 0) return;

        auto goldForm = RE::TESForm::LookupByID<RE::TESBoundObject>(0x0000000F);
        int32_t currentGold = player->GetItemCount(goldForm);

        int32_t debt = (currentGold < ghost) ? (ghost - currentGold) : 0;
        int32_t goldToTakeBack = (currentGold < ghost) ? currentGold : ghost;

        if (goldToTakeBack > 0) {
            player->RemoveItem(goldForm, goldToTakeBack, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
        }

        if (debt > 0) {
            int32_t remainingDebt = debt;
            auto inv = player->GetInventory();

            // Track totals for cleaner, batched notifications
            std::map<std::string, int32_t> removedTotals;

            for (auto& [item, data] : inv) {
                if (remainingDebt <= 0) break;
                if (item && GemValues.contains(item->GetFormID())) {
                    int32_t price = GetMeanGemPrice(item);
                    int32_t count = data.first;

                    int32_t itemsToRemove = 0;
                    for (int i = 0; i < count && remainingDebt > 0; ++i) {
                        itemsToRemove++;
                        remainingDebt -= price;
                    }

                    if (itemsToRemove > 0) {
                        player->RemoveItem(item, itemsToRemove, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
                        removedTotals[item->GetName()] += itemsToRemove;
                    }
                }
            }

            // Send one summary notification per unique gem type
            for (auto const& [name, total] : removedTotals) {
                std::string msg = "Traded " + std::to_string(total) + "x " + name;
                RE::DebugNotification(msg.c_str());
            }

            if (remainingDebt < 0) {
                int32_t change = std::abs(remainingDebt);
                player->AddObjectToContainer(goldForm, nullptr, change, nullptr);
                RE::DebugNotification(("Received " + std::to_string(change) + "g in change.").c_str());
            }
        }
    }

    void ToggleMod() {
        bool newState = !g_modEnabled.load();
        g_modEnabled.store(newState);

        if (newState) {
            auto player = RE::PlayerCharacter::GetSingleton();
            auto gemGold = GetTotalGemWealth();
            RE::DebugNotification("Trading in gems: ON");
            RE::DebugNotification(("Gem Credit: " + std::to_string(gemGold)).c_str());
        }
        else {
            RE::DebugNotification("Trading in gems: OFF");
        }
    }

    class MenuWatcher : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        static MenuWatcher* GetSingleton() { static MenuWatcher singleton; return &singleton; }
        virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (!a_event) return RE::BSEventNotifyControl::kContinue;

            if (a_event->menuName == RE::BarterMenu::MENU_NAME || a_event->menuName == RE::DialogueMenu::MENU_NAME) {
                if (a_event->opening) {
                    Inject();
                }
                else {
                    // Using TaskInterface to ensure Settle() runs after the menu is fully closed
                    SKSE::GetTaskInterface()->AddTask([]() { Settle(); });
                }
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class InputHandler : public RE::BSTEventSink<RE::InputEvent*> {
    public:
        static InputHandler* GetSingleton() { static InputHandler singleton; return &singleton; }
        virtual RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override {
            if (!a_event) return RE::BSEventNotifyControl::kContinue;
            for (auto event = *a_event; event; event = event->next) {
                auto button = event->AsButtonEvent();
                if (button && button->IsDown() && button->GetIDCode() == g_toggleKey.load()) {
                    ToggleMod();
                    break;
                }
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);

    TradeInGems::LoadSettings();

    SKSE::GetMessagingInterface()->RegisterListener("SKSE", [](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            RE::UI::GetSingleton()->AddEventSink(TradeInGems::MenuWatcher::GetSingleton());
        }
        if (msg->type == SKSE::MessagingInterface::kInputLoaded) {
            RE::BSInputDeviceManager::GetSingleton()->AddEventSink(TradeInGems::InputHandler::GetSingleton());
        }
        });

    return true;
}