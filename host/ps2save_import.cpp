// Import standalone PS2 saves (.psu, .cbs, .max) into a PS2 memory card image.
//
// Usage:
//   ps2save-import [--memcard caminho/memcard.ps2] save1 [save2 ...]
//
// Without --memcard, PS2_MEMCARD is used if set, otherwise
// games/naruto/memcard.ps2 (the PC launcher's memory card).

#include "ps2/ps2save.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

int main(int argc, char **argv) {
    std::string memcard;
    std::vector<std::string> inputs;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--memcard" || arg == "-m") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "ps2save-import: falta o caminho depois de %s\n", arg.c_str());
                return 2;
            }
            memcard = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Uso: ps2save-import [--memcard card.ps2] save.psu|save.cbs|save.max [...]\n"
                        "Importa saves individuais do PS2 para o Memory Card (8 MB).\n"
                        "Sem --memcard: usa PS2_MEMCARD ou games/naruto/memcard.ps2.\n");
            return 0;
        } else if (arg == "--") {
            for (++i; i < argc; ++i) inputs.emplace_back(argv[i]);
            break;
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "ps2save-import: opção desconhecida: %s\n", arg.c_str());
            return 2;
        } else {
            inputs.push_back(arg);
        }
    }
    if (inputs.empty()) {
        std::fprintf(stderr, "Uso: ps2save-import [--memcard card.ps2] save.psu|save.cbs|save.max [...]\n");
        return 2;
    }
    if (memcard.empty()) {
        if (const char *env = std::getenv("PS2_MEMCARD"); env && *env) memcard = env;
        else memcard = "games/naruto/memcard.ps2";
    }

    int failures = 0;
    for (const std::string &input : inputs) {
        const ps2::save::ImportResult r = ps2::save::import_file(input, memcard);
        if (r.ok) {
            std::printf("Importado: %s (%u arquivo(s))%s -> %s\n", r.save_name.c_str(), r.files,
                        r.replaced ? " [substituído]" : "", memcard.c_str());
        } else {
            std::fprintf(stderr, "Erro em %s: %s\n", input.c_str(), r.error.c_str());
            if (!r.save_name.empty()) std::fprintf(stderr, "  save: %s\n", r.save_name.c_str());
            ++failures;
        }
    }
    if (failures) {
        std::fprintf(stderr, "%d arquivo(s) não importado(s).\n", failures);
        return 1;
    }
    std::printf("Memory Card atualizado: %s\n", memcard.c_str());
    return 0;
}
