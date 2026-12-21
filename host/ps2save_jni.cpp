// JNI bridge for importing standalone PS2 saves (.psu/.cbs/.max) into a
// memory card image on Android (libps2save.so). The launcher process does not
// load libmain.so, so this small library carries only the save importer core.

#include <jni.h>

#include "ps2/ps2save.hpp"

#include <string>

namespace {

std::string from_java(JNIEnv *env, jstring s) {
    if (!s) return {};
    const char *utf = env->GetStringUTFChars(s, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(s, utf);
    return out;
}

jstring to_java(JNIEnv *env, const std::string &s) {
    return env->NewStringUTF(s.c_str());
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL Java_com_nun5_recomp_Ps2SaveImporter_nativeImport(
    JNIEnv *env, jclass, jstring input_path, jstring memcard_path) {
    const std::string input = from_java(env, input_path);
    const std::string card = from_java(env, memcard_path);
    const ps2::save::ImportResult r = ps2::save::import_file(input, card);
    if (!r.ok) return to_java(env, "ERR\n" + (r.error.empty() ? std::string("falha ao importar") : r.error));
    std::string out = "OK\n" + r.save_name + "\n" + std::to_string(r.files) + "\n" + (r.replaced ? "1" : "0");
    return to_java(env, out);
}
