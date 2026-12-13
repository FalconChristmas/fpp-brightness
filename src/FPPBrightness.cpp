#include <fpp-pch.h>

#include <fstream>
#include <sstream>
#include <string>
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <climits>
#include <cstdlib>

#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <chrono>
#include <thread>
#include <cmath>
#include <cctype>
#include <mutex>

#include "fpphttp.h"
#include "common.h"
#include "settings.h"
#include "Plugin.h"
#include "Plugins.h"
#include "log.h"
#include "Events.h"
#include "MultiSync.h"
#include "channeloutput/ChannelOutputSetup.h"
#include "fppversion_defines.h"
#include "commands/Commands.h"
#include "Sequence.h"
#include "Warnings.h"

// Values arrive from MQTT payloads, MultiSync plugin data, the /Brightness API
// path and command arguments, so anything can show up (a Home Assistant light
// publishes "ON"/"OFF").  std::stoi throws on those, and nothing above the MQTT
// and MultiSync callbacks catches on older FPP builds, so a bad value aborted
// fppd.  Same parse as stoi (leading whitespace, trailing junk ignored), but
// a value with no number in it is reported instead of thrown.
static bool parseInt(const std::string &s, int &out)
{
    const char *str = s.c_str();
    char *end = nullptr;
    errno = 0;
    long v = std::strtol(str, &end, 10);
    if (end == str || errno == ERANGE || v < INT_MIN || v > INT_MAX)
    {
        return false;
    }
    out = (int)v;
    return true;
}

class FPPBrightnessPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelDataPlugin, public FPPPlugins::APIProviderPlugin
{
public:
    // The "true" asks FPP to watch config/plugin.fpp-brightness and call
    // settingChanged() below, so editing the exclude ranges no longer needs an
    // fppd restart.
    FPPBrightnessPlugin() : FPPPlugins::Plugin("fpp-brightness", true), FPPPlugins::ChannelDataPlugin(), FPPPlugins::APIProviderPlugin()
    {
        int startBrightness = 100;
        configLocation = FPP_DIR_CONFIG("/plugin.fpp-brightness.json");
        if (FileExists(configLocation))
        {
            Json::Value root;
            if (LoadJsonFromFile(configLocation, root))
            {
                if (root.isMember("brightness"))
                {
                    startBrightness = root["brightness"].asInt();
                }
            }
        }
        setBrightness(startBrightness, false);
        setRangeExcludes(settings["BrightnessExcludeRanges"]);
        excludeModelsSetting = settings["BrightnessExcludeModels"];
        resolveExcludedModels();
        registerCommand();
    }
    virtual ~FPPBrightnessPlugin() {}

    class SetBrightnessCommand : public Command
    {
    public:
        SetBrightnessCommand(FPPBrightnessPlugin *p) : Command("Brightness"), plugin(p)
        {
            args.push_back(CommandArg("brightness", "int", "Brightness").setRange(0, 200).setDefaultValue("100"));
        }

        virtual std::unique_ptr<Command::Result> run(const std::vector<std::string> &args) override
        {
            int brightness = 100;
            if (args.size() >= 1)
            {
                brightness = std::atoi(args[0].c_str());
            }
            if (brightness > 200)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be set above 200");
            }
            if (brightness < 0)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be set below 0");
            }
            plugin->resetFade();
            plugin->setBrightness(brightness, false);
            return std::make_unique<Command::Result>("Brightness Set");
        }
        FPPBrightnessPlugin *plugin;
    };
    class AdjustBrightnessCommand : public Command
    {
    public:
        AdjustBrightnessCommand(FPPBrightnessPlugin *p) : Command("Brightness Adjust"), plugin(p)
        {
            args.push_back(CommandArg("brightness", "int", "Brightness").setRange(-100, 100).setDefaultValue("0"));
        }

        virtual std::unique_ptr<Command::Result> run(const std::vector<std::string> &args) override
        {
            int adjust = 0;
            if (args.size() >= 1 && !parseInt(args[0], adjust))
            {
                return std::make_unique<Command::ErrorResult>("Brightness adjustment is not a number");
            }
            if (plugin->brightness + adjust > 200)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be adjusted above 200");
            }
            if (plugin->brightness + adjust < 0)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be adjusted below 0");
            }
            plugin->resetFade();
            plugin->setBrightness(plugin->brightness + adjust, false);
            return std::make_unique<Command::Result>("Brightness Adjusted");
        }
        FPPBrightnessPlugin *plugin;
    };
    class FadeBrightnessCommand : public Command
    {
    public:
        FadeBrightnessCommand(FPPBrightnessPlugin *p) : Command("Brightness Fade"), plugin(p)
        {
            args.push_back(CommandArg("brightness", "int", "End brightness").setRange(0, 200).setDefaultValue("100"));
            args.push_back(CommandArg("duration", "int", "Duration (seconds)").setRange(0, 14400).setDefaultValue("60"));
        }

        virtual std::unique_ptr<Command::Result> run(const std::vector<std::string> &args) override
        {
            int newBrightness = 100;
            int duration = 60;
            if (args.size() >= 1 && !parseInt(args[0], newBrightness))
            {
                return std::make_unique<Command::ErrorResult>("Brightness is not a number");
            }
            if (args.size() >= 2 && !parseInt(args[1], duration))
            {
                return std::make_unique<Command::ErrorResult>("Fade duration is not a number");
            }
            if (newBrightness > 200)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be faded above 200");
            }
            if (newBrightness < 0)
            {
                return std::make_unique<Command::ErrorResult>("Brightness cannot be faded below 0");
            }
            plugin->fade(newBrightness, duration);
            return std::make_unique<Command::Result>("Brightness Fade");
        }

        FPPBrightnessPlugin *plugin;
    };

    // The exclude commands change the channel ranges (not the excluded
    // models) and save them to BrightnessExcludeRanges, the same setting the
    // plugin page edits, so a change survives an fppd restart.
    enum class ExcludeOp
    {
        Set,
        Add,
        Remove
    };
    class ExcludeRangesCommand : public Command
    {
    public:
        ExcludeRangesCommand(FPPBrightnessPlugin *p, const std::string &n, const std::string &descript, ExcludeOp o)
            : Command(n, descript), plugin(p), op(o)
        {
            // Optional so Set can be sent blank to clear every exclusion.
            args.push_back(CommandArg("ranges", "string", "Channels (e.g. 1-512,1000)", op == ExcludeOp::Set).setDefaultValue(""));
        }

        virtual std::unique_ptr<Command::Result> run(const std::vector<std::string> &args) override
        {
            std::vector<std::pair<uint32_t, uint32_t>> parsed;
            std::string arg = args.empty() ? "" : args[0];
            std::string bad;
            if (!parseRanges(arg, parsed, bad))
            {
                return std::make_unique<Command::ErrorResult>("Invalid channel range: " + bad);
            }
            if (parsed.empty() && op != ExcludeOp::Set)
            {
                return std::make_unique<Command::ErrorResult>("No channels given");
            }
            std::string result;
            if (!plugin->changeExcludes(op, parsed, result))
            {
                return std::make_unique<Command::ErrorResult>(result);
            }
            return std::make_unique<Command::Result>("Brightness exclude ranges: " + result);
        }
        FPPBrightnessPlugin *plugin;
        ExcludeOp op;
    };

    void registerCommand()
    {
        addOwnedCommand(new SetBrightnessCommand(this));
        addOwnedCommand(new AdjustBrightnessCommand(this));
        addOwnedCommand(new FadeBrightnessCommand(this));
        addOwnedCommand(new ExcludeRangesCommand(this, "Brightness Exclude Set",
                                                 "Replace the channels brightness leaves alone. Blank clears the list.", ExcludeOp::Set));
        addOwnedCommand(new ExcludeRangesCommand(this, "Brightness Exclude Add",
                                                 "Stop applying brightness to these channels.", ExcludeOp::Add));
        addOwnedCommand(new ExcludeRangesCommand(this, "Brightness Exclude Remove",
                                                 "Apply brightness to these channels again.", ExcludeOp::Remove));
    }

    // These Command subclasses are declared here, so their vtables live in this
    // plugin's .so and they hold a back-pointer to this plugin. Both are gone
    // once the plugin is unloaded, so it has to take them back itself.
    void addOwnedCommand(Command *c)
    {
        myCommands.push_back(c);
        CommandManager::INSTANCE.addCommand(c);
    }
    void removeOwnedCommands()
    {
        for (Command *c : myCommands)
        {
            // removeCommand() only unregisters - CommandManager deletes whatever
            // is still in its registry at shutdown, so taking one back means
            // owning it again.
            CommandManager::INSTANCE.removeCommand(c);
            delete c;
        }
        myCommands.clear();
    }

    // Nothing here is asynchronous, so no readiness predicate is needed.
    virtual std::function<bool()> shutdown() override
    {
        removeOwnedCommands();
        setModelWarnings({});
        return nullptr;
    }

    void handleBrightnessRequest(const HttpRequestPtr &req,
                                 std::function<void(const HttpResponsePtr &)> &&callback)
    {
        std::string path = req->path();
        std::vector<std::string> pieces;
        std::istringstream ss(path);
        std::string piece;
        while (std::getline(ss, piece, '/'))
        {
            if (!piece.empty())
                pieces.push_back(piece);
        }

        if (pieces.size() > 1)
        {
            std::vector<std::string> vals;
            for (size_t x = 1; x < pieces.size(); x++)
            {
                vals.push_back(pieces[x]);
            }
            setBrightness(vals);
        }

        std::string v = std::to_string(brightness);
        callback(makeStringResponse(v, 200));
    }
    virtual void multiSyncData(const uint8_t *data, int len) override
    {
        std::vector<std::string> v;
        std::string s = (char *)data;
        int start = 0;
        for (int x = 0; x < len; x++)
        {
            if (s[x] == '/')
            {
                v.push_back(s.substr(start, x - start));
                start = x + 1;
            }
        }
        if (len != start)
        {
            v.push_back(s.substr(start, len - start));
        }

        for (int x = 0; x < v.size(); x++)
        {
            // some path that includes the Brightness part
            if (v[x] == "Brightness")
            {
                for (int y = 0; y <= x; y++)
                {
                    v.erase(v.begin());
                }
                x = v.size();
            }
        }
        setBrightness(v);
    }
    void setBrightness(std::vector<std::string> &vals)
    {
        while (vals.size() < 2)
        {
            vals.push_back("");
        }
        std::string p1 = vals[0];
        if (p1 == "FadeUp")
        {
            std::string p2 = vals[1];
            int len = 0;
            if (p2 != "" && parseInt(p2, len))
            {
                {
                    std::lock_guard<std::recursive_mutex> l(stateLock);
                    endFadeTime = lastms + len;
                    startFadeBrightness = brightness;
                    endFadeBrightness = 100;
                    startFadeTime = lastms;
                }

                std::string data = p1 + "/" + p2;
                int dlen = data.size() + 1;
                if (multiSync->isMultiSyncEnabled())
                    multiSync->SendPluginData(name, (uint8_t *)data.c_str(), dlen);
            }
        }
        else if (p1 == "FadeDown")
        {
            std::string p2 = vals[1];
            int len = 0;
            if (p2 != "" && parseInt(p2, len))
            {
                {
                    std::lock_guard<std::recursive_mutex> l(stateLock);
                    endFadeTime = lastms + len;
                    startFadeBrightness = brightness;
                    endFadeBrightness = 0;
                    startFadeTime = lastms;
                }

                std::string data = p1 + "/" + p2;
                int dlen = data.size() + 1;
                if (multiSync->isMultiSyncEnabled())
                    multiSync->SendPluginData(name, (uint8_t *)data.c_str(), dlen);
            }
        }
        else if (p1 != "")
        {
            int i = 0;
            if (!parseInt(p1, i))
            {
                LogWarn(VB_PLUGIN, "Brightness: ignoring '%s', not a brightness value\n", p1.c_str());
                return;
            }
            resetFade();
            setBrightness(i);
        }
    }
    void unregisterApis() override
    {
        // Both the handler and the Events callback are this plugin's code, so
        // they have to be gone before the library can be.
        // unregisterPluginApi() does not return until no request is inside the
        // handler and the handler itself has been destroyed.
        FPPPlugins::unregisterPluginApi("/Brightness");
        FPPPlugins::unregisterPluginApi("/BrightnessExcludes");
        Events::RemoveCallback("/Brightness");
    }
    void registerApis() override
    {
        // Registered through FPP rather than drogon::app() directly: drogon has
        // no route removal, so a handler registered straight with it could
        // never be withdrawn and would pin this plugin in memory. family=true
        // covers /Brightness/<value> and /Brightness/FadeUp/<ms> as well.
        FPPPlugins::registerPluginApi(
            "/Brightness",
            [this](const HttpRequestPtr &req, HttpCallback &&callback)
            {
                handleBrightnessRequest(req, std::move(callback));
            },
            {drogon::Get}, true);

        // Its own root, not /Brightness/excludes: everything under /Brightness
        // is read as a brightness value.
        FPPPlugins::registerPluginApi(
            "/BrightnessExcludes",
            [this](const HttpRequestPtr &req, HttpCallback &&callback)
            {
                std::string body;
                {
                    std::lock_guard<std::recursive_mutex> l(stateLock);
                    body = excludeInfoJson;
                }
                callback(makeStringResponse(body, 200, "application/json"));
            },
            {drogon::Get}, false);

        std::function<void(const std::string &topic, const std::string &payload)> f = [this](const std::string &topic, const std::string &payload)
        {
            multiSyncData((uint8_t *)payload.c_str(), payload.size() + 1);
        };
        Events::AddCallback("/Brightness", f);
    }

    virtual void modifyChannelData(int ms, uint8_t *seqData) override
    {
        // Held for the whole frame: the brightness map, the fade and the
        // ranges are all changed from other threads (commands, HTTP, MQTT,
        // MultiSync, settings). Recursive because the fade below calls
        // setBrightness(), which takes it too.
        std::lock_guard<std::recursive_mutex> l(stateLock);

        // We need real time, not sequence time in case a sequence is not
        // running, so use GetTimeMS here instead of passed-in ms.
        lastms = GetTimeMS();

        if (startFadeTime != -1)
        {
            if (lastms >= endFadeTime)
            {
                startFadeTime = -1;
                setBrightness(endFadeBrightness, false);
            }
            else
            {
                float f = 1.0 * (lastms - startFadeTime) / (endFadeTime - startFadeTime);
                int newb = (int)(f * (endFadeBrightness - startFadeBrightness)) + startFadeBrightness;
                setBrightness(newb, false, true);
            }
        }
        calcRanges();
        for (auto &a : ranges)
        {
            int len = a.second;
            for (int x = 0, start = a.first; x < len; x++, start++)
            {
                seqData[start] = map[seqData[start]];
            }
        }
    }

    std::vector<std::pair<uint32_t, uint32_t>> subtractRanges(const std::vector<std::pair<uint32_t, uint32_t>> &src, const std::vector<std::pair<uint32_t, uint32_t>> &sub)
    {
        std::vector<std::pair<uint32_t, uint32_t>> result;

        for (const auto &srcRange : src)
        {
            // Start with the full source range and progressively subtract exclude ranges
            std::vector<std::pair<uint32_t, uint32_t>> currentRanges;
            currentRanges.push_back(srcRange);

            // Process each exclude range
            for (const auto &excludeRange : sub)
            {
                std::vector<std::pair<uint32_t, uint32_t>> newRanges;

                for (const auto &curRange : currentRanges)
                {
                    // Check if exclude range overlaps with current range
                    if (excludeRange.second < curRange.first || excludeRange.first > curRange.second)
                    {
                        // No overlap - keep the current range as-is
                        newRanges.push_back(curRange);
                    }
                    else if (excludeRange.first <= curRange.first && excludeRange.second >= curRange.second)
                    {
                        // Exclude range completely covers current range - skip it (don't add to newRanges)
                    }
                    else if (excludeRange.first > curRange.first && excludeRange.second < curRange.second)
                    {
                        // Exclude range is completely within current range - split into two ranges
                        // Add the portion before the exclude (if excludeRange.first > 0)
                        if (excludeRange.first > 0)
                        {
                            newRanges.push_back(std::make_pair(curRange.first, excludeRange.first - 1));
                        }
                        // Add the portion after the exclude (if excludeRange.second < UINT32_MAX)
                        if (excludeRange.second < UINT32_MAX)
                        {
                            newRanges.push_back(std::make_pair(excludeRange.second + 1, curRange.second));
                        }
                    }
                    else if (excludeRange.first <= curRange.first)
                    {
                        // Exclude range overlaps the start - keep only the end portion
                        if (excludeRange.second < UINT32_MAX)
                        {
                            newRanges.push_back(std::make_pair(excludeRange.second + 1, curRange.second));
                        }
                    }
                    else
                    {
                        // Exclude range overlaps the end - keep only the start portion
                        if (excludeRange.first > 0)
                        {
                            newRanges.push_back(std::make_pair(curRange.first, excludeRange.first - 1));
                        }
                    }
                }

                currentRanges = newRanges;
            }

            // Add all remaining ranges to the result
            for (const auto &range : currentRanges)
            {
                if (range.first <= range.second)
                {
                    result.push_back(range);
                }
            }
        }

        return result;
    }

    // Parses "1-100, 250, 300-400" (1-based, inclusive) into 0-based
    // inclusive pairs. A piece that is not a channel or a low-high range is
    // skipped; the first one is returned in 'bad' and the result is false.
    static bool parseRanges(const std::string &str, std::vector<std::pair<uint32_t, uint32_t>> &out, std::string &bad)
    {
        out.clear();
        bad.clear();
        bool ok = true;
        for (auto r : split(str, ','))
        {
            r.erase(std::remove_if(r.begin(), r.end(), ::isspace), r.end());
            if (r.empty())
            {
                continue;
            }
            size_t idx = r.find('-');
            std::string fp = idx == std::string::npos ? r : r.substr(0, idx);
            std::string ep = idx == std::string::npos ? r : r.substr(idx + 1);
            unsigned long long st = 0;
            unsigned long long en = 0;
            bool valid = !fp.empty() && !ep.empty() &&
                         fp.size() <= 10 && ep.size() <= 10 &&
                         fp.find_first_not_of("0123456789") == std::string::npos &&
                         ep.find_first_not_of("0123456789") == std::string::npos;
            if (valid)
            {
                st = std::strtoull(fp.c_str(), nullptr, 10);
                en = std::strtoull(ep.c_str(), nullptr, 10);
                valid = st != 0 && en >= st && en <= UINT32_MAX;
            }
            if (!valid)
            {
                if (ok)
                {
                    bad = r;
                }
                ok = false;
                continue;
            }
            out.emplace_back((uint32_t)(st - 1), (uint32_t)(en - 1));
        }
        return ok;
    }

    // Sorts and joins overlapping or touching ranges so Add can be repeated
    // without the list growing.
    static std::vector<std::pair<uint32_t, uint32_t>> mergeRanges(std::vector<std::pair<uint32_t, uint32_t>> r)
    {
        std::sort(r.begin(), r.end());
        std::vector<std::pair<uint32_t, uint32_t>> result;
        for (auto &a : r)
        {
            if (!result.empty() && (uint64_t)a.first <= (uint64_t)result.back().second + 1)
            {
                result.back().second = std::max(result.back().second, a.second);
            }
            else
            {
                result.push_back(a);
            }
        }
        return result;
    }

    // The setting's own format, 1-based; empty for no ranges.
    static std::string formatRanges(const std::vector<std::pair<uint32_t, uint32_t>> &r)
    {
        std::string s;
        for (auto &a : r)
        {
            if (!s.empty())
            {
                s += ",";
            }
            s += std::to_string((uint64_t)a.first + 1);
            if (a.second != a.first)
            {
                s += "-" + std::to_string((uint64_t)a.second + 1);
            }
        }
        return s;
    }

    // From the plugin page's setting, at startup and when the file changes
    // (which includes after an exclude command has saved it).
    void setRangeExcludes(const std::string &value)
    {
        std::vector<std::pair<uint32_t, uint32_t>> parsed;
        std::string bad;
        if (!parseRanges(value, parsed, bad))
        {
            // Keep the pieces that did parse rather than dropping the setting.
            LogWarn(VB_PLUGIN, "Brightness: ignoring invalid exclude range '%s'\n", bad.c_str());
        }
        std::lock_guard<std::recursive_mutex> l(stateLock);
        rangeExcludes = mergeRanges(parsed);
        rangesValid = false;
    }

    // Applies the change right away, then saves it. saveLock is held across
    // both so two commands cannot save out of order, but stateLock is dropped
    // before the file write so output frames never wait on the SD card.
    bool changeExcludes(ExcludeOp op, const std::vector<std::pair<uint32_t, uint32_t>> &r, std::string &result)
    {
        std::lock_guard<std::mutex> saveGuard(saveLock);
        std::string value;
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            switch (op)
            {
            case ExcludeOp::Set:
                rangeExcludes = mergeRanges(r);
                break;
            case ExcludeOp::Add:
                rangeExcludes.insert(rangeExcludes.end(), r.begin(), r.end());
                rangeExcludes = mergeRanges(rangeExcludes);
                break;
            case ExcludeOp::Remove:
                rangeExcludes = subtractRanges(rangeExcludes, r);
                break;
            }
            rangesValid = false;
            value = formatRanges(rangeExcludes);
        }
        result = value.empty() ? "(none)" : value;
        LogInfo(VB_PLUGIN, "Brightness: exclude ranges now %s\n", result.c_str());
        // FPP's file monitor sees the write and calls settingChanged(), which
        // reloads the same list from the file.
        if (!saveSetting("BrightnessExcludeRanges", value))
        {
            result = "Exclude ranges set to " + result + " but could not be saved; they will be lost when fppd restarts";
            return false;
        }
        return true;
    }

    // Writes key = "value" into config/plugin.fpp-brightness the way the
    // plugin page's WriteSettingToFile() does: in place under an flock, other
    // lines left as they are.
    bool saveSetting(const std::string &key, const std::string &value)
    {
        std::string fname = FPP_DIR_CONFIG("/plugin.fpp-brightness");
        bool existed = FileExists(fname);
        int fd = open(fname.c_str(), O_RDWR | O_CREAT, 0664);
        if (fd < 0)
        {
            LogErr(VB_PLUGIN, "Brightness: cannot open %s: %s\n", fname.c_str(), strerror(errno));
            return false;
        }
        if (!existed)
        {
            // fppd runs as root; give the new file the config directory's owner
            // so the plugin page can still write it.
            struct stat st;
            if (stat(FPP_DIR_CONFIG("").c_str(), &st) == 0 && fchown(fd, st.st_uid, st.st_gid) != 0)
            {
                LogWarn(VB_PLUGIN, "Brightness: cannot chown %s: %s\n", fname.c_str(), strerror(errno));
            }
        }
        flock(fd, LOCK_EX);

        std::string contents;
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0)
        {
            contents.append(buf, n);
        }

        std::string line = key + " = \"" + value + "\"";
        std::string out;
        bool found = false;
        std::istringstream in(contents);
        std::string l;
        while (std::getline(in, l))
        {
            size_t eq = l.find('=');
            std::string k = eq == std::string::npos ? "" : l.substr(0, eq);
            k.erase(std::remove_if(k.begin(), k.end(), ::isspace), k.end());
            if (k == key)
            {
                if (found)
                {
                    continue;
                }
                l = line;
                found = true;
            }
            out += l + "\n";
        }
        if (!found)
        {
            out += line + "\n";
        }

        bool ok = lseek(fd, 0, SEEK_SET) == 0 && ftruncate(fd, 0) == 0;
        for (size_t off = 0; ok && off < out.size();)
        {
            ssize_t w = write(fd, out.data() + off, out.size() - off);
            if (w <= 0)
            {
                ok = false;
            }
            else
            {
                off += w;
            }
        }
        if (!ok)
        {
            LogErr(VB_PLUGIN, "Brightness: cannot write %s: %s\n", fname.c_str(), strerror(errno));
        }
        flock(fd, LOCK_UN);
        close(fd);
        return ok;
    }

    // Called with stateLock held. fppd swaps in a new output range snapshot
    // when it reloads its outputs without a restart, so a different pointer
    // means the ranges have to be worked out again.
    void calcRanges()
    {
        auto outputRanges = GetOutputRangesSnapshot();
        if (!rangesValid || outputRanges != rangesSource)
        {
            ranges.clear();
            std::vector<std::pair<uint32_t, uint32_t>> excludes = modelExcludes;
            excludes.insert(excludes.end(), rangeExcludes.begin(), rangeExcludes.end());
            if (excludes.empty())
            {
                ranges = *outputRanges;
            }
            else
            {
                std::vector<std::pair<uint32_t, uint32_t>> srcRanges;
                for (auto &rng : *outputRanges)
                {
                    uint32_t end = rng.first + rng.second - 1;
                    srcRanges.emplace_back(rng.first, end);
                }
                // If this comes back empty every channel is excluded, so
                // nothing gets dimmed.
                for (auto &a : subtractRanges(srcRanges, excludes))
                {
                    ranges.emplace_back(a.first, a.second - a.first + 1);
                }
            }
            rangesSource = outputRanges;
            rangesValid = true;
        }
    }

    // Model names and wildcard patterns from BrightnessExcludeModels, turned
    // into channel ranges from model-overlays.json. fppd itself only loads
    // that file at startup, and FPP Connect restarts fppd after uploading
    // models, so the file is read here at startup and when the setting
    // changes. Other ways of replacing the file (the Pixel Overlay Models
    // page, backup restore, xLights automation) leave fppd on the old models
    // until the next restart; this plugin also stays on them unless the
    // setting is saved in the meantime, when it reads the new file.
    void resolveExcludedModels()
    {
        std::string spec;
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            spec = excludeModelsSetting;
        }

        std::vector<std::string> entries;
        for (auto &e : split(spec, ','))
        {
            std::string t = trimSpaces(e);
            if (!t.empty())
                entries.push_back(t);
        }

        struct ModelDef
        {
            std::string name;
            int start;
            int count;
        };
        std::vector<ModelDef> models;
        bool modelsRead = false;
        bool modelsFileExists = false;
        if (!entries.empty())
        {
            Json::Value root;
            std::string file = FPP_DIR_CONFIG("/model-overlays.json");
            modelsFileExists = FileExists(file);
            if (modelsFileExists && LoadJsonFromFile(file, root) && root.isObject() && root["models"].isArray())
            {
                modelsRead = true;
                for (const auto &m : root["models"])
                {
                    if (!m.isObject() || !m["Name"].isString())
                        continue;
                    // FB and Sub models have no single channel span of their own.
                    if (m.isMember("Type") && (!m["Type"].isString() || m["Type"].asString() != "Channel"))
                        continue;
                    int start = 0;
                    int count = 0;
                    if (!jsonInt(m["StartChannel"], start) || !jsonInt(m["ChannelCount"], count))
                        continue;
                    if (start < 1 || count < 1 || start > FPPD_MAX_CHANNELS)
                        continue;
                    count = std::min(count, FPPD_MAX_CHANNELS - start + 1);
                    std::string modelName = m["Name"].asString();
                    // fppd turns '/' into '_' (PixelOverlayModel::normalizedName).
                    std::replace(modelName.begin(), modelName.end(), '/', '_');
                    models.push_back({trimSpaces(modelName), start, count});
                }
            }
        }

        std::vector<std::pair<uint32_t, uint32_t>> newExcludes;
        std::vector<std::string> warnings;
        Json::Value info(Json::objectValue);
        info["setting"] = spec;
        info["entries"] = Json::Value(Json::arrayValue);
        if (!entries.empty() && !modelsRead)
        {
            warnings.push_back(modelsFileExists
                                   ? "Brightness: the Pixel Overlay Models file could not be read, so excluded models are still being adjusted. Upload Models from xLights FPP Connect again."
                                   : "Brightness: this FPP has no Pixel Overlay Models, so excluded models are still being adjusted. Upload Models from xLights FPP Connect.");
        }
        for (auto &entry : entries)
        {
            Json::Value je;
            je["entry"] = entry;
            je["models"] = Json::Value(Json::arrayValue);
            // An entry that is a model's name (a ticked box) means that model,
            // even when the name itself contains * or ?.
            bool exactName = false;
            for (auto &m : models)
            {
                if (sameName(entry, m.name))
                {
                    exactName = true;
                    break;
                }
            }
            for (auto &m : models)
            {
                if (exactName ? sameName(entry, m.name) : wildcardMatch(entry, m.name))
                {
                    newExcludes.emplace_back((uint32_t)(m.start - 1), (uint32_t)((int64_t)m.start + m.count - 2));
                    Json::Value jm;
                    jm["name"] = m.name;
                    jm["startChannel"] = m.start;
                    jm["channelCount"] = m.count;
                    je["models"].append(jm);
                    LogInfo(VB_PLUGIN, "Brightness: excluding model %s (channels %d-%d) for '%s'\n",
                            m.name.c_str(), m.start, m.start + m.count - 1, entry.c_str());
                }
            }
            // A wildcard is allowed to match nothing yet (it is there for
            // models added later); the status table shows it. A plain name
            // that matches nothing is a typo or a renamed model.
            bool isPattern = entry.find_first_of("*?") != std::string::npos;
            if (modelsRead && je["models"].empty() && !isPattern)
            {
                warnings.push_back("Brightness: no Pixel Overlay Model is named '" + bannerText(entry) + "' (groups and submodels are not matched), so it is still being adjusted");
            }
            info["entries"].append(je);
        }
        info["modelsFound"] = modelsRead;
        info["warnings"] = Json::Value(Json::arrayValue);
        for (auto &w : warnings)
        {
            LogWarn(VB_PLUGIN, "%s\n", w.c_str());
            info["warnings"].append(w);
        }

        setModelWarnings(warnings);

        std::string infoJson = SaveJsonToString(info);
        std::lock_guard<std::recursive_mutex> l(stateLock);
        modelExcludes = newExcludes;
        excludeInfoJson = infoJson;
        rangesValid = false;
    }

    // Each banner is retracted with the exact text it was raised with: here
    // when the setting is resolved again, and from shutdown() on unload. A
    // restart clears them anyway and resolves again. If the models change
    // without a restart (only the restart flag is set) a banner stays until
    // that restart (or the setting is saved again), on purpose.
    void setModelWarnings(const std::vector<std::string> &warnings)
    {
        for (auto &w : modelWarnings)
        {
            if (std::find(warnings.begin(), warnings.end(), w) == warnings.end())
                WarningHolder::RemoveWarning(w);
        }
        for (auto &w : warnings)
        {
            if (std::find(modelWarnings.begin(), modelWarnings.end(), w) == modelWarnings.end())
                WarningHolder::AddWarning(w);
        }
        modelWarnings = warnings;
    }

    // The way fppd reads these fields (PixelOverlayModel::configInt): a
    // number, or a number in a string. Anything else, or a value outside int,
    // is refused rather than letting jsoncpp throw.
    static bool jsonInt(const Json::Value &v, int &out)
    {
        if (v.isNumeric() && !v.isBool())
        {
            double d = v.asDouble();
            if (d < INT_MIN || d > INT_MAX)
                return false;
            out = (int)d;
            return true;
        }
        if (v.isString())
        {
            std::string str = v.asString();
            char *end = nullptr;
            errno = 0;
            long l = std::strtol(str.c_str(), &end, 10);
            if (str.empty() || errno || *end != '\0' || l < INT_MIN || l > INT_MAX)
                return false;
            out = (int)l;
            return true;
        }
        return false;
    }

    // FPP 10.0-10.2 put banner text into the page as HTML, so leave out the
    // characters that could become markup there. The status table on the
    // plugin page shows the entry as typed.
    static std::string bannerText(std::string s)
    {
        s.erase(std::remove_if(s.begin(), s.end(), [](char c)
                               { return c == '<' || c == '>' || c == '&'; }),
                s.end());
        return s;
    }

    static std::string trimSpaces(const std::string &s)
    {
        size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos)
            return "";
        size_t e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    }

    // xLights uploads model names with spaces turned into '_' and fppd turns
    // '/' into '_', so all three count as the same character, as do upper and
    // lower case.
    static bool sameNameChar(char a, char b)
    {
        if (a == ' ' || a == '/')
            a = '_';
        if (b == ' ' || b == '/')
            b = '_';
        return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
    }

    static bool sameName(const std::string &a, const std::string &b)
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); i++)
        {
            if (!sameNameChar(a[i], b[i]))
                return false;
        }
        return true;
    }

    // '*' matches any run of characters and '?' any one. Nothing else is
    // special, so names with [ ] match literally.
    static bool wildcardMatch(const std::string &pattern, const std::string &text)
    {
        size_t p = 0, t = 0, starP = std::string::npos, starT = 0;
        while (t < text.size())
        {
            if (p < pattern.size() && pattern[p] == '*')
            {
                starP = p++;
                starT = t;
            }
            else if (p < pattern.size() && (pattern[p] == '?' || sameNameChar(pattern[p], text[t])))
            {
                p++;
                t++;
            }
            else if (starP != std::string::npos)
            {
                p = starP + 1;
                t = ++starT;
            }
            else
            {
                return false;
            }
        }
        while (p < pattern.size() && pattern[p] == '*')
            p++;
        return p == pattern.size();
    }

    // A fade step is not saved; the value the fade ends on is.
    void setBrightness(int i, bool sendSync = true, bool fadeStep = false)
    {
        if (i > 200)
        {
            i = 200;
        }
        if (i < 0)
        {
            i = 0;
        }
        bool changed = false;
        bool save = false;
        {
            std::lock_guard<std::recursive_mutex> l(stateLock);
            changed = brightness != i;
            if (changed)
            {
                brightness = i;
                fillMap(i);
            }
            if (!fadeStep && brightness != savedBrightness)
            {
                savedBrightness = brightness;
                save = true;
            }
        }
        if (save)
        {
            Json::Value val;
            val["brightness"] = i;
            SaveJsonToFile(val, configLocation);
        }
        if (sendSync && multiSync->isMultiSyncEnabled())
        {
            std::string s = std::to_string(i);
            int len = s.size() + 1;
            multiSync->SendPluginData(name, (uint8_t *)s.c_str(), len);
        }
    }

    // Called with stateLock held.
    void fillMap(int i)
    {
        {
            for (int x = 0; x < 256; x++)
            {
                float b = x * (float)i;
                b /= 100.0f;
                int newb = std::round(b);
                if (newb == 0 && b > 0.2)
                {
                    newb = 1;
                }
                if (newb > 255)
                {
                    newb = 255;
                }
                map[x] = newb;
            }
        }
    }

    // Called by FPP when config/plugin.fpp-brightness changes, both when the
    // plugin page saves and after an exclude command saves; the base class
    // has already updated settings[key]. The next output frame picks the new
    // ranges up.
    virtual void settingChanged(const std::string &key, const std::string &value) override
    {
        if (key == "BrightnessExcludeRanges")
        {
            LogInfo(VB_PLUGIN, "Brightness: exclude ranges changed, recalculating\n");
            setRangeExcludes(value);
        }
        else if (key == "BrightnessExcludeModels")
        {
            LogInfo(VB_PLUGIN, "Brightness: excluded models changed, recalculating\n");
            {
                std::lock_guard<std::recursive_mutex> l(stateLock);
                excludeModelsSetting = value;
            }
            resolveExcludedModels();
        }
    }

    void resetFade()
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        startFadeTime = -1;
    }

    void fade(int newBrightness, int duration = 60)
    {
        std::lock_guard<std::recursive_mutex> l(stateLock);
        startFadeBrightness = brightness;
        endFadeBrightness = newBrightness;
        startFadeTime = lastms;
        endFadeTime = lastms + (duration * 1000);

        LogDebug(VB_PLUGIN, "Setup fade from %d-%d for time %d-%d (%d ms)\n",
                 startFadeBrightness, endFadeBrightness,
                 startFadeTime, endFadeTime, endFadeTime - startFadeTime);
    }

    std::string configLocation;
    long long startFadeTime = -1;
    long long endFadeTime = 0;
    int startFadeBrightness = 0;
    int endFadeBrightness = 0;

    int brightness = -1;
    int savedBrightness = -1;
    long long lastms = 0;
    uint8_t map[256];
    std::vector<Command *> myCommands;

    // Held by the exclude commands across change and save.
    std::mutex saveLock;

    // The output thread reads these every frame; settingChanged() comes in
    // on the main loop. stateLock guards everything below, and the
    // brightness, fade and map members above.
    std::recursive_mutex stateLock;
    // (start, count) pairs brightness is applied to, built from the
    // excludes; rebuilt when rangesValid is false or the outputs change.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    bool rangesValid = false;
    std::shared_ptr<const std::vector<std::pair<uint32_t, uint32_t>>> rangesSource;
    // 0-based inclusive channel pairs from Exclude Ranges or the commands.
    std::vector<std::pair<uint32_t, uint32_t>> rangeExcludes;
    std::string excludeModelsSetting;
    std::vector<std::pair<uint32_t, uint32_t>> modelExcludes;
    std::string excludeInfoJson = "{}";
    // Only touched from the constructor, settingChanged() and shutdown().
    std::vector<std::string> modelWarnings;
};

// Safe to dlclose() on unload: no threads, no timers, no CurlManager requests,
// no epoll descriptors and no drogon client objects, so nothing outside this
// library can still be holding a pointer into it once unregisterApis() and
// shutdown() have returned. The routes go through registerPluginApi(), the
// Events callback comes back in unregisterApis(), and the six commands are
// withdrawn and deleted in shutdown().
FPP_PLUGIN_SUPPORTS_UNLOAD()

extern "C"
{
    FPPPlugins::Plugin *createPlugin()
    {
        return new FPPBrightnessPlugin();
    }
}
