#ifndef CN_HOST_AUDIO_H
#define CN_HOST_AUDIO_H
#include <CoreAudio/CoreAudio.h>
#include <pthread.h>
// Save and restore only the setting we changed. Never mute an unsupported device.
static pthread_mutex_t muteLock = PTHREAD_MUTEX_INITIALIZER;
static AudioDeviceID mutedDevice = kAudioObjectUnknown;
static AudioObjectPropertyAddress muteProperty;
static UInt32 oldMute;
static Float32 oldVolume;
static bool usingVolume;
static bool mute_output(void) {
    pthread_mutex_lock(&muteLock);
    if (mutedDevice != kAudioObjectUnknown) {
        pthread_mutex_unlock(&muteLock);
        return true;
    }
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    AudioObjectPropertyAddress def = {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    bool ok = false;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &def, 0, NULL, &size, &dev) == noErr && dev != kAudioObjectUnknown) {
        AudioObjectPropertyAddress p = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
        Boolean writable = false;
        size = sizeof(oldMute);
        if (AudioObjectHasProperty(dev, &p) && AudioObjectIsPropertySettable(dev, &p, &writable) == noErr && writable &&
           AudioObjectGetPropertyData(dev, &p, 0, NULL, &size, &oldMute) == noErr) {
            UInt32 one = 1;
            ok = AudioObjectSetPropertyData(dev, &p, 0, NULL, sizeof(one), &one) == noErr;
            usingVolume = false;
        }
        if (!ok) {
            p.mSelector = kAudioDevicePropertyVolumeScalar;
            writable = false;
            size = sizeof(oldVolume);
            if (AudioObjectHasProperty(dev, &p) && AudioObjectIsPropertySettable(dev, &p, &writable) == noErr && writable &&
               AudioObjectGetPropertyData(dev, &p, 0, NULL, &size, &oldVolume) == noErr) {
                Float32 zero = 0;
                ok = AudioObjectSetPropertyData(dev, &p, 0, NULL, sizeof(zero), &zero) == noErr;
                usingVolume = true;
            }
        }
        if (ok) {
            mutedDevice = dev;
            muteProperty = p;
        }
    }
    pthread_mutex_unlock(&muteLock);
    return ok;
}

static void restore_output(void) {
    pthread_mutex_lock(&muteLock);
    if (mutedDevice != kAudioObjectUnknown) {
        if (usingVolume) {
            Float32 now = 1;
            UInt32 n = sizeof(now);
            if (AudioObjectGetPropertyData(mutedDevice, &muteProperty, 0, NULL, &n, &now) == noErr && now == 0)
                AudioObjectSetPropertyData(mutedDevice, &muteProperty, 0, NULL, sizeof(oldVolume), &oldVolume);
        } else {
            UInt32 now = 0, n = sizeof(now);
            if (AudioObjectGetPropertyData(mutedDevice, &muteProperty, 0, NULL, &n, &now) == noErr && now == 1)
                AudioObjectSetPropertyData(mutedDevice, &muteProperty, 0, NULL, sizeof(oldMute), &oldMute);
        }
        mutedDevice = kAudioObjectUnknown;
    }
    pthread_mutex_unlock(&muteLock);
}
#endif
