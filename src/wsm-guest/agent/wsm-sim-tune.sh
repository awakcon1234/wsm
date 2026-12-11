#!/bin/zsh
# Runs inside the macOS runtime when an iOS Simulator window shows up. Makes each booted
# simulated device lighter, once per device: there is no GPU behind it, so Liquid Glass blurs and
# iOS' background indexing/analysis took most of the runtime's CPU.
#
#   wsm-sim-tune.sh   -> "TUNED <udid>" per device changed now
#
# - Reduce Motion and Reduce Transparency (Liquid Glass without its live blurs)
# - search indexing, photo/media analysis, Siri suggestions and Apple Intelligence off
#   (search inside the simulated device finds nothing; apps run as before)
# - Simulator windows without the device bezel (fewer pixels to draw and stream)
# - apsd (push service) off: it can't reach Apple's push servers from this runtime and retried
#   4-5 times a second, logging ~1,500 lines a second; with the two diagnosticd that store them,
#   ~30% of a core for nothing. `xcrun simctl push` still delivers (it doesn't go through apsd).
# A device is tuned again when this version is newer than the one it was tuned with.
# Not the simulator's logging: CoreSimulator rewrites that setting at every boot and refuses to
# boot a device whose setting it can't write.
devices=~/Library/Developer/CoreSimulator/Devices
VERSION=2
defaults write com.apple.iphonesimulator ShowChrome -bool false
xcrun simctl list devices booted 2>/dev/null | sed -nE 's/.*\(([0-9A-F-]{36})\) \(Booted\).*/\1/p' | while read -r udid; do
    marker="$devices/$udid/data/Library/Preferences/.wsm-tuned"
    [[ -f "$marker" && "$(cat "$marker" 2>/dev/null)" -ge $VERSION ]] 2>/dev/null && continue
    run() { xcrun simctl spawn "$udid" "$@" >/dev/null 2>&1; }
    run defaults write com.apple.Accessibility ReduceMotionEnabled -bool true
    run defaults write com.apple.Accessibility ReduceTransparencyEnabled -bool true
    run defaults write com.apple.Accessibility EnhancedBackgroundContrastEnabled -bool true
    for s in searchd mediaanalysisd mediaanalysisd.service photoanalysisd suggestd siriknowledged \
             spotlightknowledged spotlightknowledged.updater biomesyncd knowledgeconstructiond \
             intelligenceplatformd intelligencetasksd intelligenceflowd intelligencecontextd callintelligenced apsd; do
        run launchctl disable "system/com.apple.$s"
        run launchctl bootout "system/com.apple.$s"
    done
    echo $VERSION > "$marker" && echo "TUNED $udid"
done
# A device still starting is tuned on a later run.
xcrun simctl list devices 2>/dev/null | grep -q "(Booting)" && echo "BOOTING"
exit 0
