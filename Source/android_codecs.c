/*
 * Copyright 2017 Archos SA
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "global.h"
#include "debug.h"
#include "av.h"
#include "device_config.h"

#include "jni.h"

/*
 * Android only:
 * read /system/etc/media_codecs.xml using MediaCodecList c++ class in order to
 * get supported codecs by the device.
 *
 * Used only for DTS/WMA WMV/MPEG2 Dolby Vision support
 */

#define DLHELPER_HEADER "dlhelper_mediacodeclist.h"
#include "dlhelper.h"

#define DBG if(0)
#define ERR if(1)

extern JavaVM *myVm;
static jclass jCodecDiscoveryClass;
static jmethodID jCodecSupportedMethod;
static jmethodID jGetCodecForProfileMethod;
static jmethodID jGetDoViModeMethod;
static jmethodID jGetVideoCodecMethod;
static jmethodID jGetDisplayHdrMethod;
static jmethodID jGetAdaptivePlaybackMethod;
static jmethodID jIsProfileAdvertisedMethod;

void acodecs_init(void) {
    int willDetach = 0;
	JNIEnv * env = NULL;
	if ((*myVm)->GetEnv(myVm, (void**)&env, JNI_VERSION_1_4) != JNI_OK) {
		DBG serprintf("ERROR: acodecs_init GetEnv failed\n");
		if(((*myVm)->AttachCurrentThread(myVm, &env, NULL)) != 0 ) {
			ERR serprintf("ERROR: acodecs_init Attach to JVM failed\n");
            return;
		}
		else
			willDetach = 1;
	}

    const char* javaName = "com/archos/mediacenter/video/utils/CodecDiscovery";

	DBG serprintf("%s\n", javaName);
	jCodecDiscoveryClass = (*env)->NewGlobalRef(env, (*env)->FindClass(env, javaName));
	jthrowable exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:FindClass\n");
		(*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return;
    }

	jCodecSupportedMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass, "isCodecTypeSupported", "(Ljava/lang/String;Z)Z");
	exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:isCodecTypeSupported\n");
		(*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return;
    }

	jGetCodecForProfileMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass, "getCodecForProfile", "(Ljava/lang/String;I)Ljava/lang/String;");
	exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:getCodecForProfile\n");
		(*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return;
    }

	jGetDoViModeMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass, "getDoViMode", "()I");
	exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:getDoViMode\n");
		(*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return;
    }

    // Optional for compatibility with older Java clients of this native library.
    jGetVideoCodecMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass,
        "getVideoCodecForFormat", "(Ljava/lang/String;IIIDI)Ljava/lang/String;");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    jGetDisplayHdrMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass,
        "getPlaybackHdrCapabilities", "()I");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    jGetAdaptivePlaybackMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass,
        "getAdaptivePlaybackMode", "()I");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    jIsProfileAdvertisedMethod = (*env)->GetStaticMethodID(env, jCodecDiscoveryClass,
        "isProfileAdvertised", "(Ljava/lang/String;I)Z");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	if (willDetach)
		(*myVm)->DetachCurrentThread(myVm);
}

int acodecs_is_type_supported(const char *type, int is_sw_allowed)
{
	JNIEnv * env = NULL;
	int i;
	int willDetach = 0;
	jboolean result = 0;

	if ((*myVm)->GetEnv(myVm, (void**)&env, JNI_VERSION_1_4) != JNI_OK) {
		DBG serprintf("ERROR: acodecs_is_type_supported GetEnv failed\n");
		if(((*myVm)->AttachCurrentThread(myVm, &env, NULL)) != 0 ) {
			ERR serprintf("ERROR: acodecs_is_type_supported Attach to JVM failed\n");
                        return 0;
		}
		else
			willDetach = 1;
	}

	const jstring string = (*env)->NewStringUTF(env, type);
	result = (*env)->CallStaticBooleanMethod(env, jCodecDiscoveryClass, jCodecSupportedMethod, string, (jboolean) is_sw_allowed);
	jthrowable exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:acodecs_is_type_supported CallStaticBooleanMethod\n");
		(*env)->ExceptionDescribe(env);
		(*env)->ExceptionClear(env);
		return 1;
	}

	(*env)->DeleteLocalRef(env, string);
	
	if (willDetach)
		(*myVm)->DetachCurrentThread(myVm);

	return result;
}

const char* acodecs_get_for_profile(const char *mime_type, int profile)
{
	JNIEnv * env = NULL;
	int i;
	int willDetach = 0;
    const char *ret = NULL;

	if ((*myVm)->GetEnv(myVm, (void**)&env, JNI_VERSION_1_4) != JNI_OK) {
		DBG serprintf("ERROR: %s GetEnv failed\n", __FUNCTION__);
		if(((*myVm)->AttachCurrentThread(myVm, &env, NULL)) != 0 ) {
			ERR serprintf("ERROR: %s Attach to JVM failed\n", __FUNCTION__);
                        return 0;
		}
		else
			willDetach = 1;
	}

	const jstring string = (*env)->NewStringUTF(env, mime_type);
	jstring result = (*env)->CallStaticObjectMethod(env, jCodecDiscoveryClass, jGetCodecForProfileMethod, string, (jint) profile);
	jthrowable exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_init:acodecs_is_type_supported CallStaticBooleanMethod\n");
		(*env)->ExceptionDescribe(env);
		(*env)->ExceptionClear(env);
		return NULL;
	}
	(*env)->DeleteLocalRef(env, string);

    if (result == NULL) goto end;
    const char* cResult = (*env)->GetStringUTFChars(env, result, NULL);
    if (cResult == NULL) goto end;
    ERR serprintf("Getting %s %s %d returned %s\n", __FUNCTION__, mime_type, profile, cResult);

    // XXX Caller must free me!
    ret = strdup(cResult);
    (*env)->ReleaseStringUTFChars(env, result, cResult);

	
end:
	if (willDetach)
		(*myVm)->DetachCurrentThread(myVm);

	return ret;
}

const char *acodecs_get_video_decoder(const char *mime, int profile,
    int width, int height, double frame_rate, int index)
{
    if (!jGetVideoCodecMethod)
        return index == 0 && !strcmp(mime, "video/dolby-vision")
            ? acodecs_get_for_profile(mime, profile) : NULL;
    JNIEnv *env = NULL;
    int detach = 0;
    char *name = NULL;
    if ((*myVm)->GetEnv(myVm, (void **)&env, JNI_VERSION_1_4) != JNI_OK) {
        if ((*myVm)->AttachCurrentThread(myVm, &env, NULL) != JNI_OK) return NULL;
        detach = 1;
    }
    jstring type = (*env)->NewStringUTF(env, mime);
    jstring result = NULL;
    if (type) result = (*env)->CallStaticObjectMethod(env, jCodecDiscoveryClass,
        jGetVideoCodecMethod, type, profile, width, height, frame_rate, index);
    if (!(*env)->ExceptionCheck(env) && result) {
        const char *utf = (*env)->GetStringUTFChars(env, result, NULL);
        if (utf) {
            name = strdup(utf);
            (*env)->ReleaseStringUTFChars(env, result, utf);
        }
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
    if (result) (*env)->DeleteLocalRef(env, result);
    if (type) (*env)->DeleteLocalRef(env, type);
    if (detach) (*myVm)->DetachCurrentThread(myVm);
    return name;
}

int acodecs_is_profile_advertised(const char *mime, int profile)
{
    if (!jIsProfileAdvertisedMethod) return 0;
    JNIEnv *env = NULL;
    int detach = 0;
    if ((*myVm)->GetEnv(myVm, (void **)&env, JNI_VERSION_1_4) != JNI_OK) {
        if ((*myVm)->AttachCurrentThread(myVm, &env, NULL) != JNI_OK) return 0;
        detach = 1;
    }
    int advertised = 0;
    jstring type = (*env)->NewStringUTF(env, mime);
    if (type) {
        advertised = (*env)->CallStaticBooleanMethod(env, jCodecDiscoveryClass,
            jIsProfileAdvertisedMethod, type, profile) ? 1 : 0;
        (*env)->DeleteLocalRef(env, type);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        advertised = 0;
    }
    if (detach) (*myVm)->DetachCurrentThread(myVm);
    return advertised;
}

static int get_codec_int(jmethodID method, int fallback)
{
    if (!method) return fallback;
    JNIEnv *env = NULL;
    int detach = 0;
    if ((*myVm)->GetEnv(myVm, (void **)&env, JNI_VERSION_1_4) != JNI_OK) {
        if ((*myVm)->AttachCurrentThread(myVm, &env, NULL) != JNI_OK) return fallback;
        detach = 1;
    }
    int result = (*env)->CallStaticIntMethod(env, jCodecDiscoveryClass, method);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        result = fallback;
    }
    if (detach) (*myVm)->DetachCurrentThread(myVm);
    return result;
}

int acodecs_get_display_hdr_capabilities(void)
{
    return get_codec_int(jGetDisplayHdrMethod, -1);
}

int acodecs_get_adaptive_playback_mode(void)
{
    return get_codec_int(jGetAdaptivePlaybackMethod, 0);
}

int acodecs_get_dovi_mode(void)
{
	JNIEnv * env = NULL;
	int willDetach = 0;
	jint result = 0;

	if ((*myVm)->GetEnv(myVm, (void**)&env, JNI_VERSION_1_4) != JNI_OK) {
		DBG serprintf("ERROR: %s GetEnv failed\n", __FUNCTION__);
		if(((*myVm)->AttachCurrentThread(myVm, &env, NULL)) != 0 ) {
			ERR serprintf("ERROR: %s Attach to JVM failed\n", __FUNCTION__);
			return 0;
		}
		else
			willDetach = 1;
	}

	result = (*env)->CallStaticIntMethod(env, jCodecDiscoveryClass, jGetDoViModeMethod);
	jthrowable exception = (*env)->ExceptionOccurred(env);
	if (exception) {
		ERR serprintf("!!!EXCEPTION: acodecs_get_dovi_mode CallStaticIntMethod\n");
		(*env)->ExceptionDescribe(env);
		(*env)->ExceptionClear(env);
		result = 0;
	}

	if (willDetach)
		(*myVm)->DetachCurrentThread(myVm);

	return result;
}

int acodecs_is_supported(int format, int is_video, int is_sw_allowed)
{
	int i;
	const char *types[5] = { NULL, NULL, NULL, NULL, NULL };

	DBG serprintf("acodecs_is_supported(%d, is_video %d)\n", format, is_video);
	// to have the disable SW fake HW codec in Android via CodecDiscovery
	// you need to have a types array entry declared
	if (is_video) {
		switch (format) {
		case VIDEO_FORMAT_MPG4:
			types[0] = "video/mp4";
			types[1] = "video/mp4v-es";
			break;
		case VIDEO_FORMAT_MPEG:
			types[0] = "video/mpeg2";
			break;
		case VIDEO_FORMAT_WMV1:
		case VIDEO_FORMAT_WMV2:
		case VIDEO_FORMAT_WMV3:
		case VIDEO_FORMAT_WMV3B:
			types[0] = "video/x-ms-wmv";
			types[1] = "video/wmv";
			types[2] = "video/wmv9";
			break;
		case VIDEO_FORMAT_VC1:
			types[0] = "video/x-ms-wmv";
			types[1] = "video/wmv";
			types[2] = "video/wmv9";
			types[3] = "video/vc1";	// Amlogic Codec2
			break;
		case VIDEO_FORMAT_HEVC:
			types[0] = "video/hevc";
			break;
		case VIDEO_FORMAT_DOLBY_VISION:
			types[0] = "video/dolby-vision";
			break;
		}
	} else {
		switch (format) {
		case WAVE_FORMAT_MSAUDIO_LOSSLESS:
		case WAVE_FORMAT_MSAUDIO1:
		case WAVE_FORMAT_MSAUDIO2:
		case WAVE_FORMAT_MSAUDIO3:
		case WAVE_FORMAT_MSAUDIO_SPEECH:
			types[0] = "audio/x-ms-wma";
			types[1] = "audio/wma";
			types[2] = "audio/wmapro";
			break;
		case WAVE_FORMAT_DTS:
		case WAVE_FORMAT_DTS_HD:
		case WAVE_FORMAT_DTS_HD_MA:
		case WAVE_FORMAT_MS_DTS:
			types[0] = "audio/dts";
			break;
		case WAVE_FORMAT_OPUS:
			types[0] = "audio/opus";
			break;
		}
	}

	i = 0;
	if (types[0]) {
		while (types[i] != NULL) {
			if (acodecs_is_type_supported(types[i], is_sw_allowed)) {
				DBG serprintf("acodecs_is_supported(%d, is_video %d) YES!\n", format, is_video);
				return 1;
			}
			++i;
		}
		return 0;
	}
	return 1;
}

#ifdef DEBUG_MSG
static void dump_acodecs()
{
	int num_codecs, i;
	const void *mcl;

	if (dlhelper_mcl_init()) {
		serprintf("dlhelper_mcl_init: FAIL\n");
		return;
	}

	serprintf("android codecs (from /system/etc/media_codecs.xml):\n");
	mcl = dl_mcl.getInstance();
	num_codecs = dl_mcl.countCodecs(mcl);
	serprintf("num_codecs: %d\n", num_codecs);
	for (i = 0; i < num_codecs; ++i) {
		serprintf("\t%s\n", dl_mcl.getCodecName(mcl, i));
	}
}

static void test_acodecs (int argc, char *argv[] ) 
{
	if( argc > 1 ) {
		int ret = acodecs_is_type_supported( argv[1], 1);
	serprintf("%s is supported: %d\n", argv[1], ret);
	}
}

DECLARE_DEBUG_COMMAND_VOID("acodecs", dump_acodecs);
DECLARE_DEBUG_COMMAND_VOID("acodecst", test_acodecs);
#endif
