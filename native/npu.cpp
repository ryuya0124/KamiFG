// QAIRT を使って Hexagon HTP 上でオプティカルフローを推定する。
// 実フレームの組ごとに遮蔽を考慮した動きを求め、GPU に渡す（fg_engine.cpp）。
// 初期化と較正が済むまでは GPU で動きを推定し、フレーム処理を待たせない。
#include "npu.h"


#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <thread>
#include <time.h>
#include <unistd.h>
#include <memory>
#include <vector>

#include "QnnInterface.h"
#include "QnnTypes.h"
#include "HTP/QnnHtpDevice.h"
#include "HTP/QnnHtpGraph.h"
#include "HTP/QnnHtpPerfInfrastructure.h"
#include "System/QnnSystemContext.h"
#include "System/QnnSystemDlc.h"
#include "System/QnnSystemInterface.h"
#include "galaxy.h"
extern FgConfig g_cfg;
#include "log.h"

namespace {

// 同一世代の Stub と Skel を混ぜないよう、ディレクトリ単位で配置先を選ぶ。
const char *runtime_dir(const char *primary, const char *legacy) {
    return access(primary, R_OK | X_OK) == 0 ? primary : legacy;
}

std::string model_path_for(const char *name) {
    return std::string(runtime_dir(KAMIFG_MODEL_DIR, KAMIFG_LEGACY_MODEL_DIR)) + "/" + name;
}

double now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

void qnn_log(const char *fmt, QnnLog_Level_t level, uint64_t, va_list args) {
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, args);
    if (level <= QNN_LOG_LEVEL_ERROR) LOGW("[QNN] %s", buf);
    else if (level <= QNN_LOG_LEVEL_WARN && g_kamifg_verbose > 1) LOGW("[QNN] %s", buf);
    else LOGD("[QNN] %s", buf);
}

bool read_all(const char *path, std::vector<uint8_t> &out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return false;
    }
    out.resize((size_t)st.st_size);
    size_t off = 0;
    while (off < out.size()) {
        ssize_t r = read(fd, out.data() + off, out.size() - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    return off == out.size();
}

bool write_all(const char *path, const void *data, size_t n) {
    std::string tmp = std::string(path) + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
    if (off != n || rename(tmp.c_str(), path) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

const Qnn_TensorV1_t &tv1(const Qnn_Tensor_t &t) { return t.v1; }
Qnn_TensorV1_t &tv1(Qnn_Tensor_t &t) { return t.v1; }

size_t tensor_elems(const Qnn_Tensor_t &t) {
    size_t n = 1;
    for (uint32_t i = 0; i < tv1(t).rank; i++) n *= tv1(t).dimensions[i];
    return n;
}

uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i += 61) h = (h ^ p[i]) * 1099511628211ull;
    return h ^ n;
}

// 名前や次元配列は DLC やシステムコンテキストと一緒に解放される場合があるため、
// QNN が所有するテンソルの記述を参照先ごと複製する。
struct TensorDesc {
    Qnn_Tensor_t t = QNN_TENSOR_INIT;
    std::vector<uint32_t> dims;
    std::string name;
    void set(const Qnn_Tensor_t &src) {
        t = src;
        name = tv1(src).name ? tv1(src).name : "";
        dims.assign(tv1(src).dimensions, tv1(src).dimensions + tv1(src).rank);
        tv1(t).name = name.c_str();
        tv1(t).dimensions = dims.data();
        tv1(t).memType = QNN_TENSORMEMTYPE_RAW;
        tv1(t).clientBuf = {nullptr, 0};
        if (t.version == QNN_TENSOR_VERSION_2) {
            t.v2.isDynamicDimensions = nullptr;
            t.v2.isProduced = 0;
        }
    }
};

} // 無名名前空間の終端

// アプリの名前空間から dlsym で参照できないリンカーのシンボルは、
// ディスク上の linker64 の ELF 動的シンボル表から解決する。
static void *find_linker_symbol(const char *want) {
    FILE *mf = fopen("/proc/self/maps", "re");
    if (!mf) return nullptr;
    char line[640], path[512] = {0};
    unsigned long base = 0;
    while (fgets(line, sizeof(line), mf)) {
        unsigned long a, off;
        char perm[8];
        if (sscanf(line, "%lx-%*lx %7s %lx %*s %*s %511s", &a, perm, &off, path) != 4) continue;
        const char *b = strrchr(path, '/');
        if (b && !strcmp(b, "/linker64") && off == 0) {
            base = a;
            break;
        }
    }
    fclose(mf);
    if (!base) return nullptr;
    std::vector<uint8_t> f;
    if (!read_all(path, f) || f.size() < sizeof(Elf64_Ehdr)) return nullptr;
    auto *eh = (const Elf64_Ehdr *)f.data();
    if (eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf64_Shdr) > f.size()) return nullptr;
    auto *sh = (const Elf64_Shdr *)(f.data() + eh->e_shoff);
    // マッピング開始位置から最初の PT_LOAD の仮想アドレスを引いてロード時の差分を求める。
    auto *ph = (const Elf64_Phdr *)(f.data() + eh->e_phoff);
    unsigned long first_vaddr = 0;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD) {
            first_vaddr = ph[i].p_vaddr & ~0xfffUL;
            break;
        }
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_DYNSYM && sh[i].sh_type != SHT_SYMTAB) continue;
        if (sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr &strs = sh[sh[i].sh_link];
        if (sh[i].sh_offset + sh[i].sh_size > f.size() || strs.sh_offset + strs.sh_size > f.size()) continue;
        auto *sym = (const Elf64_Sym *)(f.data() + sh[i].sh_offset);
        size_t n = sh[i].sh_size / sizeof(Elf64_Sym);
        const char *str = (const char *)f.data() + strs.sh_offset;
        for (size_t k = 0; k < n; k++)
            if (sym[k].st_name < strs.sh_size && sym[k].st_value && !strcmp(str + sym[k].st_name, want))
                return (void *)(base - first_vaddr + sym[k].st_value);
    }
    return nullptr;
}

struct NpuFlow::Impl {
    void *h_sys = nullptr, *h_htp = nullptr;
    void *h_rpc = nullptr, *h_prepare = nullptr;
    std::vector<void *> stubs;
    std::string old_adsp;
    bool changed_adsp = false, had_adsp = false;
    const QnnSystemInterface_t *sys = nullptr;
    const QnnInterface_t *qnn = nullptr;
    Qnn_LogHandle_t log = nullptr;
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    TensorDesc in, in2, out;  // 実フレーム、GPU の事前推定、補正後の動き
    uint32_t power_id = 0;
    bool have_power = false;
    QnnHtpDevice_PerfInfrastructure_t perf{};
    std::string graph_name;
    // 照明用の KDepthNet は同じデバイス上に専用のコンテキストとグラフを持つ。
    Qnn_ContextHandle_t dctx = nullptr;
    Qnn_GraphHandle_t dgraph = nullptr;
    TensorDesc din, dout;

    void release_depth() {
        if (dctx && qnn && qnn->QNN_INTERFACE_VER_NAME.contextFree)
            qnn->QNN_INTERFACE_VER_NAME.contextFree(dctx, nullptr);
        dctx = nullptr;
        dgraph = nullptr;
    }

    // プロバイダーの関数テーブルが有効なうちに、依存関係の逆順で解放する。
    ~Impl() {
        release_depth();
        if (qnn) {
            const auto &q = qnn->QNN_INTERFACE_VER_NAME;
            if (have_power && perf.destroyPowerConfigId) perf.destroyPowerConfigId(power_id);
            if (context && q.contextFree) q.contextFree(context, nullptr);
            if (device && q.deviceFree) q.deviceFree(device);
            if (backend && q.backendFree) q.backendFree(backend);
            if (log && q.logFree) q.logFree(log);
        }
        if (h_prepare) dlclose(h_prepare);
        if (h_sys) dlclose(h_sys);
        if (h_htp) dlclose(h_htp);
        for (auto it = stubs.rbegin(); it != stubs.rend(); ++it) dlclose(*it);
        if (h_rpc) dlclose(h_rpc);
        if (changed_adsp) {
            if (had_adsp) setenv("ADSP_LIBRARY_PATH", old_adsp.c_str(), 1);
            else unsetenv("ADSP_LIBRARY_PATH");
        }
    }
};


// KFlowNet のグラフ構築
// KFM1 の先頭は識別子「KFM1」と、各 32 ビット符号なし整数の版、幅、高さ、層数。
// 各層には名前（8 バイト）、出力・入力チャネル数、カーネル幅、ストライド（各 u32）、重み（fp16、HWIO 順）、バイアス（fp16）が続く。
namespace {

struct GraphBuilder {
    const QNN_INTERFACE_VER_TYPE &q;
    Qnn_GraphHandle_t g;
    std::vector<std::unique_ptr<std::vector<uint32_t>>> dims;   // 要素の参照先を固定する。
    std::vector<std::unique_ptr<std::string>> names;
    std::vector<std::unique_ptr<std::vector<uint8_t>>> blobs;
    int serial = 0;
    bool ok = true;

    Qnn_Tensor_t tensor(Qnn_TensorType_t type, std::initializer_list<uint32_t> d, const void *data = nullptr,
                        size_t bytes = 0, Qnn_DataType_t dt = QNN_DATATYPE_FLOAT_16) {
        dims.emplace_back(new std::vector<uint32_t>(d));
        names.emplace_back(new std::string("t" + std::to_string(serial++)));
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.version = QNN_TENSOR_VERSION_1;
        auto &v = t.v1;
        v.name = names.back()->c_str();
        v.type = type;
        v.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
        v.dataType = dt;
        v.quantizeParams = QNN_QUANTIZE_PARAMS_INIT;
        v.rank = (uint32_t)dims.back()->size();
        v.dimensions = dims.back()->data();
        v.memType = QNN_TENSORMEMTYPE_RAW;
        if (data) {
            blobs.emplace_back(new std::vector<uint8_t>((const uint8_t *)data, (const uint8_t *)data + bytes));
            v.clientBuf = {blobs.back()->data(), (uint32_t)bytes};
        }
        if (q.tensorCreateGraphTensor(g, &t) != QNN_SUCCESS) ok = false;
        return t;
    }

    void node(const char *type, std::vector<Qnn_Param_t> params, std::vector<Qnn_Tensor_t> in,
              std::vector<Qnn_Tensor_t> out) {
        names.emplace_back(new std::string("n" + std::to_string(serial++)));
        Qnn_OpConfig_t op = QNN_OPCONFIG_INIT;
        op.version = QNN_OPCONFIG_VERSION_1;
        op.v1.name = names.back()->c_str();
        op.v1.packageName = QNN_OP_PACKAGE_NAME_QTI_AISW;
        op.v1.typeName = type;
        op.v1.numOfParams = (uint32_t)params.size();
        op.v1.params = params.data();
        op.v1.numOfInputs = (uint32_t)in.size();
        op.v1.inputTensors = in.data();
        op.v1.numOfOutputs = (uint32_t)out.size();
        op.v1.outputTensors = out.data();
        if (q.graphAddNode(g, op) != QNN_SUCCESS) {
            LOGW("npu: graphAddNode(%s) failed", type);
            ok = false;
        }
    }

    Qnn_Param_t tparam(const char *name, std::initializer_list<uint32_t> d, const std::vector<uint32_t> &vals) {
        Qnn_Param_t p = QNN_PARAM_INIT;
        p.paramType = QNN_PARAMTYPE_TENSOR;
        p.name = name;
        p.tensorParam = tensor(QNN_TENSOR_TYPE_STATIC, d, vals.data(), vals.size() * 4, QNN_DATATYPE_UINT_32);
        return p;
    }
    Qnn_Param_t sparam_bool(const char *name, bool v) {
        Qnn_Param_t p = QNN_PARAM_INIT;
        p.paramType = QNN_PARAMTYPE_SCALAR;
        p.name = name;
        p.scalarParam.dataType = QNN_DATATYPE_BOOL_8;
        p.scalarParam.bool8Value = v ? 1 : 0;
        return p;
    }
    Qnn_Param_t sparam_u32(const char *name, uint32_t v) {
        Qnn_Param_t p = QNN_PARAM_INIT;
        p.paramType = QNN_PARAMTYPE_SCALAR;
        p.name = name;
        p.scalarParam.dataType = QNN_DATATYPE_UINT_32;
        p.scalarParam.uint32Value = v;
        return p;
    }

    struct Act { Qnn_Tensor_t t; uint32_t h, w, c; };

    Act conv(const Act &x, uint32_t cout, uint32_t k, uint32_t stride, const uint16_t *w, const uint16_t *b,
             bool relu) {
        uint32_t oh = (x.h + stride - 1) / stride, ow = (x.w + stride - 1) / stride;
        Qnn_Tensor_t wt = tensor(QNN_TENSOR_TYPE_STATIC, {k, k, x.c, cout}, w, (size_t)k * k * x.c * cout * 2);
        Qnn_Tensor_t bt = tensor(QNN_TENSOR_TYPE_STATIC, {cout}, b, (size_t)cout * 2);
        Qnn_Tensor_t y = tensor(QNN_TENSOR_TYPE_NATIVE, {1, oh, ow, cout});
        uint32_t pad = k / 2;
        node(QNN_OP_CONV_2D,
             {tparam(QNN_OP_CONV_2D_PARAM_STRIDE, {2}, {stride, stride}),
              tparam(QNN_OP_CONV_2D_PARAM_PAD_AMOUNT, {2, 2}, {pad, pad, pad, pad}),
              tparam(QNN_OP_CONV_2D_PARAM_DILATION, {2}, {1, 1}), sparam_u32(QNN_OP_CONV_2D_PARAM_GROUP, 1)},
             {x.t, wt, bt}, {y});
        Act r{y, oh, ow, cout};
        if (relu) {
            Qnn_Tensor_t z = tensor(QNN_TENSOR_TYPE_NATIVE, {1, oh, ow, cout});
            node(QNN_OP_RELU, {}, {y}, {z});
            r.t = z;
        }
        return r;
    }

    Act up_cat(const Act &low, const Act &skip) {
        Qnn_Tensor_t u = tensor(QNN_TENSOR_TYPE_NATIVE, {1, skip.h, skip.w, low.c});
        node(QNN_OP_RESIZE_BILINEAR,
             {sparam_bool(QNN_OP_RESIZE_BILINEAR_PARAM_ALIGN_CORNERS, false),
              sparam_bool(QNN_OP_RESIZE_BILINEAR_PARAM_HALF_PIXEL_CENTERS, true)},
             {low.t}, {u});
        Qnn_Tensor_t c = tensor(QNN_TENSOR_TYPE_NATIVE, {1, skip.h, skip.w, low.c + skip.c});
        node(QNN_OP_CONCAT, {sparam_u32(QNN_OP_CONCAT_PARAM_AXIS, 3)}, {u, skip.t}, {c});
        return {c, skip.h, skip.w, low.c + skip.c};
    }
};

struct KfmLayer {
    std::string name;
    uint32_t cout, cin, k, stride;
    const uint16_t *w, *b;
};

} // 無名名前空間の終端

static bool build_kflow(NpuFlow::Impl *m, const std::vector<uint8_t> &kfm) {
    const auto &q = m->qnn->QNN_INTERFACE_VER_NAME;
    uint32_t hdr[4];
    memcpy(hdr, kfm.data() + 4, 16);
    const uint32_t W = hdr[1], H = hdr[2], nl = hdr[3];
    if (hdr[0] != 2) {  // 形式 2 は実フレームと GPU の事前推定を入力する。
        LOGW("npu: KFM version %u unsupported", hdr[0]);
        return false;
    }
    std::vector<KfmLayer> L;
    size_t off = 20;
    for (uint32_t i = 0; i < nl; i++) {
        if (off + 24 > kfm.size()) return false;
        KfmLayer l;
        l.name.assign((const char *)kfm.data() + off, strnlen((const char *)kfm.data() + off, 8));
        uint32_t v[4];
        memcpy(v, kfm.data() + off + 8, 16);
        l.cout = v[0]; l.cin = v[1]; l.k = v[2]; l.stride = v[3];
        off += 24;
        size_t wb = (size_t)l.k * l.k * l.cin * l.cout * 2, bb = (size_t)l.cout * 2;
        if (off + wb + bb > kfm.size()) return false;
        l.w = (const uint16_t *)(kfm.data() + off);
        l.b = (const uint16_t *)(kfm.data() + off + wb);
        off += wb + bb;
        L.push_back(l);
    }
    if (L.size() != 12) return false;
    auto by = [&](const char *n) -> KfmLayer & {
        for (auto &l : L)
            if (l.name == n) return l;
        return L[0];
    };

    // 半精度浮動小数点を使い、グラフ確定時の最適化を強める。
    QnnHtpGraph_CustomConfig_t prec{};
    prec.option = QNN_HTP_GRAPH_CONFIG_OPTION_PRECISION;
    prec.precision = QNN_PRECISION_FLOAT16;
    QnnHtpGraph_CustomConfig_t opt{};
    opt.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
    opt.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_FINALIZE_OPTIMIZATION_FLAG;
    opt.optimizationOption.floatValue = 3.0f;
    QnnHtpGraph_CustomConfig_t vtcm{};
    vtcm.option = QNN_HTP_GRAPH_CONFIG_OPTION_VTCM_SIZE_IN_MB;
    vtcm.vtcmSizeInMB = 8;
    QnnGraph_Config_t c0 = QNN_GRAPH_CONFIG_INIT, c1 = QNN_GRAPH_CONFIG_INIT, c2 = QNN_GRAPH_CONFIG_INIT;
    c0.option = c1.option = c2.option = QNN_GRAPH_CONFIG_OPTION_CUSTOM;
    c0.customConfig = &prec;
    c1.customConfig = &opt;
    c2.customConfig = &vtcm;
    const QnnGraph_Config_t *cfg[] = {&c0, &c1, &c2, nullptr};
    m->graph_name = "kflow";
    if (q.graphCreate(m->context, "kflow", cfg, &m->graph) != QNN_SUCCESS &&
        q.graphCreate(m->context, "kflow", nullptr, &m->graph) != QNN_SUCCESS)
        return false;

    GraphBuilder gb{q, m->graph};
    Qnn_Tensor_t in = gb.tensor(QNN_TENSOR_TYPE_APP_WRITE, {1, H, W, 6});
    GraphBuilder::Act x{in, H, W, 6};
    Qnn_Tensor_t pin = gb.tensor(QNN_TENSOR_TYPE_APP_WRITE, {1, H / 2, W / 2, 4});  // GPU による動きの事前推定
    GraphBuilder::Act prior{pin, H / 2, W / 2, 4};
    auto cv = [&](const GraphBuilder::Act &a, const char *n, bool relu = true) {
        KfmLayer &l = by(n);
        return gb.conv(a, l.cout, l.k, l.stride, l.w, l.b, relu);
    };
    auto e1 = cv(x, "e1"), e2 = cv(e1, "e2"), e3 = cv(e2, "e3"), e4 = cv(e3, "e4"), e5 = cv(e4, "e5");
    auto b = cv(e5, "b");
    auto d4 = cv(gb.up_cat(b, e4), "d4");
    auto d3 = cv(gb.up_cat(d4, e3), "d3");
    auto d2 = cv(gb.up_cat(d3, e2), "d2");
    auto d1 = cv(gb.up_cat(d2, e1), "d1");
    Qnn_Tensor_t dp = gb.tensor(QNN_TENSOR_TYPE_NATIVE, {1, d1.h, d1.w, d1.c + 4});
    gb.node(QNN_OP_CONCAT, {gb.sparam_u32(QNN_OP_CONCAT_PARAM_AXIS, 3)}, {d1.t, prior.t}, {dp});
    auto r1 = cv(GraphBuilder::Act{dp, d1.h, d1.w, d1.c + 4}, "r1");
    // 動き（線形、4 チャネル）とマスク（シグモイド、1 チャネル）を結合して出力する。
    KfmLayer &h = by("head");
    std::vector<uint16_t> wf, wm;
    for (uint32_t ky = 0; ky < h.k; ky++)
        for (uint32_t kx = 0; kx < h.k; kx++)
            for (uint32_t ci = 0; ci < h.cin; ci++) {
                const uint16_t *row = h.w + ((ky * h.k + kx) * h.cin + ci) * h.cout;
                for (uint32_t co = 0; co < 4; co++) wf.push_back(row[co]);
                wm.push_back(row[4]);
            }
    auto hd = gb.conv(r1, 4, h.k, 1, wf.data(), h.b, false);
    Qnn_Tensor_t fsum = gb.tensor(QNN_TENSOR_TYPE_NATIVE, {1, hd.h, hd.w, 4});
    gb.node("ElementWiseAdd", {}, {hd.t, prior.t}, {fsum});  // GPU の事前推定に学習済みの補正量を加える。
    GraphBuilder::Act hf{fsum, hd.h, hd.w, 4};
    auto hm = gb.conv(r1, 1, h.k, 1, wm.data(), h.b + 4, false);
    Qnn_Tensor_t ms = gb.tensor(QNN_TENSOR_TYPE_NATIVE, {1, hm.h, hm.w, 1});
    gb.node(QNN_OP_SIGMOID, {}, {hm.t}, {ms});
    Qnn_Tensor_t out = gb.tensor(QNN_TENSOR_TYPE_APP_READ, {1, hf.h, hf.w, 5});
    gb.node(QNN_OP_CONCAT, {gb.sparam_u32(QNN_OP_CONCAT_PARAM_AXIS, 3)}, {hf.t, ms}, {out});
    if (!gb.ok) return false;
    m->in.set(in);
    m->in2.set(pin);
    m->out.set(out);
    return true;
}

// KDepthNet は KFM 形式 3。入力は sRGB の半精度 [1,H,W,3]、出力は逆深度 [1,H/2,W/2,1]。
static bool build_kdepth(NpuFlow::Impl *m, const std::vector<uint8_t> &kfm) {
    const auto &q = m->qnn->QNN_INTERFACE_VER_NAME;
    uint32_t hdr[4];
    memcpy(hdr, kfm.data() + 4, 16);
    const uint32_t W = hdr[1], H = hdr[2], nl = hdr[3];
    if (hdr[0] != 3) return false;
    std::vector<KfmLayer> L;
    size_t off = 20;
    for (uint32_t i = 0; i < nl; i++) {
        if (off + 24 > kfm.size()) return false;
        KfmLayer l;
        l.name.assign((const char *)kfm.data() + off, strnlen((const char *)kfm.data() + off, 8));
        uint32_t v[4];
        memcpy(v, kfm.data() + off + 8, 16);
        l.cout = v[0]; l.cin = v[1]; l.k = v[2]; l.stride = v[3];
        off += 24;
        size_t wb = (size_t)l.k * l.k * l.cin * l.cout * 2, bb = (size_t)l.cout * 2;
        if (off + wb + bb > kfm.size()) return false;
        l.w = (const uint16_t *)(kfm.data() + off);
        l.b = (const uint16_t *)(kfm.data() + off + wb);
        off += wb + bb;
        L.push_back(l);
    }
    if (L.size() != 11 && L.size() != 12) return false;  // 入力解像度の d0 層を含む第 2 版は 12 層。
    auto by = [&](const char *n) -> KfmLayer & {
        for (auto &l : L)
            if (l.name == n) return l;
        return L[0];
    };
    QnnHtpGraph_CustomConfig_t prec{};
    prec.option = QNN_HTP_GRAPH_CONFIG_OPTION_PRECISION;
    prec.precision = QNN_PRECISION_FLOAT16;
    QnnGraph_Config_t c0 = QNN_GRAPH_CONFIG_INIT;
    c0.option = QNN_GRAPH_CONFIG_OPTION_CUSTOM;
    c0.customConfig = &prec;
    const QnnGraph_Config_t *cfg[] = {&c0, nullptr};
    if (q.graphCreate(m->dctx, "kdepth", cfg, &m->dgraph) != QNN_SUCCESS &&
        q.graphCreate(m->dctx, "kdepth", nullptr, &m->dgraph) != QNN_SUCCESS)
        return false;
    GraphBuilder gb{q, m->dgraph};
    Qnn_Tensor_t in = gb.tensor(QNN_TENSOR_TYPE_APP_WRITE, {1, H, W, 3});
    GraphBuilder::Act x{in, H, W, 3};
    auto cv = [&](const GraphBuilder::Act &a, const char *n, bool relu = true) {
        KfmLayer &l = by(n);
        return gb.conv(a, l.cout, l.k, l.stride, l.w, l.b, relu);
    };
    auto e1 = cv(x, "e1"), e2 = cv(e1, "e2"), e3 = cv(e2, "e3"), e4 = cv(e3, "e4"), e5 = cv(e4, "e5");
    auto b = cv(e5, "b");
    auto d4 = cv(gb.up_cat(b, e4), "d4");
    auto d3 = cv(gb.up_cat(d4, e3), "d3");
    auto d2 = cv(gb.up_cat(d3, e2), "d2");
    auto d1 = cv(gb.up_cat(d2, e1), "d1");
    if (L.size() == 12) d1 = cv(gb.up_cat(d1, x), "d0");  // 第 2 版では入力解像度で細部を補正する。
    auto hd = cv(d1, "head", false);
    // 最終層の出力を形状変更だけでグラフの出力につなぐ。
    Qnn_Tensor_t out = gb.tensor(QNN_TENSOR_TYPE_APP_READ, {1, hd.h, hd.w, 1});
    gb.node(QNN_OP_RESHAPE, {}, {hd.t}, {out});
    if (!gb.ok) return false;
    m->din.set(in);
    m->dout.set(out);
    return true;
}

bool NpuFlow::init_depth(const std::string &cache_dir) {
    Impl *m = impl_;
    const auto &q = m->qnn->QNN_INTERFACE_VER_NAME;
    const auto &s = m->sys->QNN_SYSTEM_INTERFACE_VER_NAME;
    std::vector<uint8_t> kfm;
    if (!read_all(model_path_for("kdepth_v1.kfm").c_str(), kfm) || kfm.size() < 24 || memcmp(kfm.data(), "KFM1", 4)) {
        LOGI("npu: no depth model (neural lighting off)");
        return false;
    }
    char cache_path[512] = {0};
    if (!cache_dir.empty())
        snprintf(cache_path, sizeof(cache_path), "%s/kamifg_kdepth_%016llx_b%u.%u.ctx", cache_dir.c_str(),
                 (unsigned long long)fnv1a(kfm.data(), kfm.size()), m->qnn->apiVersion.backendApiVersion.major,
                 m->qnn->apiVersion.backendApiVersion.minor);
    bool loaded = false;
    std::vector<uint8_t> bin;
    QnnSystemContext_Handle_t sysctx = nullptr;
    if (cache_path[0] && read_all(cache_path, bin) && s.systemContextCreate && s.systemContextGetBinaryInfo &&
        s.systemContextCreate(&sysctx) == QNN_SUCCESS) {
        const QnnSystemContext_BinaryInfo_t *bi = nullptr;
        Qnn_ContextBinarySize_t bisz = 0;
        if (s.systemContextGetBinaryInfo(sysctx, bin.data(), bin.size(), &bi, &bisz) == QNN_SUCCESS && bi) {
            const QnnSystemContext_GraphInfo_t *graphs =
                bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1   ? bi->contextBinaryInfoV1.graphs
                : bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2 ? bi->contextBinaryInfoV2.graphs
                                                                          : bi->contextBinaryInfoV3.graphs;
            if (graphs) {
                const auto &g = graphs[0].graphInfoV1;
                if (g.numGraphInputs == 1 && g.numGraphOutputs == 1 &&
                    q.contextCreateFromBinary(m->backend, m->device, nullptr, bin.data(), bin.size(), &m->dctx,
                                              nullptr) == QNN_SUCCESS &&
                    q.graphRetrieve(m->dctx, g.graphName, &m->dgraph) == QNN_SUCCESS) {
                    m->din.set(g.graphInputs[0]);
                    m->dout.set(g.graphOutputs[0]);
                    loaded = true;
                }
            }
        }
        s.systemContextFree(sysctx);
        if (!loaded) {
            unlink(cache_path);
            if (m->dctx) q.contextFree(m->dctx, nullptr);
            m->dctx = nullptr;
        }
    }
    if (!loaded) {
        if (q.contextCreate(m->backend, m->device, nullptr, &m->dctx) != QNN_SUCCESS) return false;
        double t0 = now_ms();
        if (!build_kdepth(m, kfm) || q.graphFinalize(m->dgraph, nullptr, nullptr) != QNN_SUCCESS) {
            LOGW("npu: KDepthNet graph failed");
            return false;
        }
        LOGI("npu: KDepthNet built + finalized in %.0f ms", now_ms() - t0);
        Qnn_ContextBinarySize_t need = 0, wrote = 0;
        if (cache_path[0] && q.contextGetBinarySize && q.contextGetBinarySize(m->dctx, &need) == QNN_SUCCESS && need) {
            std::vector<uint8_t> out(need);
            if (q.contextGetBinary(m->dctx, out.data(), need, &wrote) == QNN_SUCCESS && wrote)
                write_all(cache_path, out.data(), wrote);
        }
    }
    const auto &iv = tv1(m->din.t), &ov = tv1(m->dout.t);
    if (iv.rank != 4 || iv.dimensions[3] != 3 || ov.rank != 4) return false;
    dinfo_.h = (int)iv.dimensions[1];
    dinfo_.w = (int)iv.dimensions[2];
    dinfo_.oh = (int)ov.dimensions[1];
    dinfo_.ow = (int)ov.dimensions[2];
    dinfo_.cin = 3;
    dinfo_.cout = 1;
    dinfo_.in_bytes = tensor_elems(m->din.t) * 2;
    dinfo_.out_bytes = tensor_elems(m->dout.t) * 2;
    LOGI("npu: KDepthNet in %dx%d -> out %dx%d", dinfo_.w, dinfo_.h, dinfo_.ow, dinfo_.oh);
    return true;
}

bool NpuFlow::run_depth(const void *in, void *out, float *ms) {
    if (!depth_ready()) return false;
    std::lock_guard<std::mutex> lk(run_mu_);
    Impl *m = impl_;
    Qnn_Tensor_t ti = m->din.t, to = m->dout.t;
    tv1(ti).clientBuf = {const_cast<void *>(in), (uint32_t)dinfo_.in_bytes};
    tv1(to).clientBuf = {out, (uint32_t)dinfo_.out_bytes};
    double t0 = now_ms();
    Qnn_ErrorHandle_t rc = m->qnn->QNN_INTERFACE_VER_NAME.graphExecute(m->dgraph, &ti, 1, &to, 1, nullptr, nullptr);
    if (ms) *ms = (float)(now_ms() - t0);
    return rc == QNN_SUCCESS;
}

static NpuFlow *g_npu = nullptr;
static std::mutex g_npu_mu;

// スワップチェーンが照明を要求した場合だけ、プロセスごとに一度バックグラウンドで構築する。
void NpuFlow::request_depth() {
    if (!ready()) return;
    int expect = 0;
    if (!depth_state_.compare_exchange_strong(expect, 1)) return;
    std::thread([this] {
        bool ok = init_depth(cache_dir_);
        if (!ok) impl_->release_depth();
        depth_ok_ = ok;
        depth_state_ = ok ? 2 : -1;
    }).detach();
}

NpuFlow *NpuFlow::get(int model_choice, int perf, const char *cache_dir) {
    std::lock_guard<std::mutex> lk(g_npu_mu);
    if (!g_npu) {
        g_npu = new NpuFlow();
        g_npu->state_ = 1;
        std::thread(&NpuFlow::init_thread, g_npu, model_choice, perf, std::string(cache_dir ? cache_dir : ""))
            .detach();
    }
    return g_npu;
}

void NpuFlow::init_thread(int model_choice, int perf, std::string cache_dir) {
    pthread_setname_np(pthread_self(), "kfg-npu-init");
    double t0 = now_ms();
    bool retry = false;
    // 端末テスト時に KAMIFG_NPU_BUNDLED で同梱版を指定できる。
    bool ok = init(model_choice, perf, cache_dir, getenv("KAMIFG_NPU_BUNDLED") != nullptr, &retry);
    if (!ok && retry) {
        // 一部の端末は標準 QNN の利用をシステムサービスに限定しているため、同梱版で再試行する。
        LOGI("npu: device QNN refused this app, retrying with the bundled runtime");
        ok = init(model_choice, perf, cache_dir, true, nullptr);
    }
    cache_dir_ = cache_dir;
    state_ = ok ? 2 : -1;
    if (ok) LOGI("npu: ready %dx%d c%d->c%d in %.0f ms", info_.w, info_.h, info_.cin, info_.cout, now_ms() - t0);
}

bool NpuFlow::init(int model_choice, int perf, const std::string &cache_dir, bool bundled_only,
                   bool *retry_bundled) {
    // プロセス初回の初期化で判定し、HTP が使えない場合はライブラリ探索も再試行もしない。
#ifdef __ANDROID__
    char manufacturer[PROP_VALUE_MAX] = {}, model[PROP_VALUE_MAX] = {}, board[PROP_VALUE_MAX] = {};
    __system_property_get("ro.soc.manufacturer", manufacturer);
    __system_property_get("ro.soc.model", model);
    __system_property_get("ro.board.platform", board);
    if (fg_is_non_qcom_soc(manufacturer, model, board) || access("/dev/fastrpc-cdsp", F_OK) != 0) {
        LOGI("npu: HTP unavailable, GPU flow only");
        return false;
    }
    const int generation = fg_htp_generation(model, board);
#else
    const int generation = 0;
#endif
    // 成功するまで impl_ に公開しない。途中で戻った場合や同梱版での再試行時も解放する。
    auto pending = std::make_unique<Impl>();
    Impl *m = pending.get();
    const std::string lib = runtime_dir(KAMIFG_LIB_DIR, KAMIFG_LEGACY_LIB_DIR);
    auto bundled = [&](const char *name, int flags = RTLD_GLOBAL) {
        return dlopen((lib + "/" + name).c_str(), RTLD_NOW | flags);
    };

    // 端末内蔵の QNN を優先する。まずベンダーの依存関係を解決できる sphal 名前空間を使い、
    // 次に公開ベンダーライブラリをアプリ側から探し、最後に同梱の QAIRT を試す。
    typedef void *(*get_ns_t)(const char *);
    get_ns_t get_ns = (get_ns_t)dlsym(RTLD_DEFAULT, "android_get_exported_namespace");
    void *sphal = get_ns ? get_ns("sphal") : nullptr;
    auto load_sphal = [&](const char *name) -> void * {
        if (!sphal) return nullptr;
        android_dlextinfo ext{};
        ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
        ext.library_namespace = (android_namespace_t *)sphal;
        return android_dlopen_ext(name, RTLD_NOW | RTLD_LOCAL, &ext);
    };
    // bionic は呼び出し元のアドレスから名前空間を選ぶ。
    // Vulkan ドライバーの読み込み後は、そのアドレスで端末の QNN を最初に探す。
    typedef void *(*loader_dlopen_t)(const char *, int, const android_dlextinfo *, const void *);
    loader_dlopen_t ldr = (loader_dlopen_t)dlsym(RTLD_DEFAULT, "__loader_android_dlopen_ext");
    if (!ldr) ldr = (loader_dlopen_t)find_linker_symbol("__loader_android_dlopen_ext");
    const void *vendor_caller = nullptr;
    if (ldr && !bundled_only) {
        FILE *mf = fopen("/proc/self/maps", "re");
        char line[640];
        while (mf && fgets(line, sizeof(line), mf)) {
            if (!strstr(line, " r-xp ") && !strstr(line, " r-xs ")) continue;
            if (!strstr(line, "/vendor/lib64/hw/vulkan.") && !strstr(line, "/vendor/lib64/libcdsprpc.so")) continue;
            unsigned long a = 0;
            if (sscanf(line, "%lx-", &a) == 1) vendor_caller = (const void *)(a + 0x1000);
            break;
        }
        if (mf) fclose(mf);
    }
    auto load_as_vendor = [&](const char *name) -> void * {
        if (!ldr || !vendor_caller) return nullptr;
        return ldr(name, RTLD_NOW | RTLD_LOCAL, nullptr, vendor_caller);
    };
    LOGI("npu: loader=%p vendor_caller=%p", (void *)ldr, vendor_caller);
    const char *source = nullptr;
    if ((m->h_htp = load_as_vendor("libQnnHtp.so"))) {
        m->h_sys = load_as_vendor("libQnnSystem.so");
        source = "device (vendor namespace)";
    } else if (ldr && vendor_caller) {
        LOGI("npu: vendor-namespace load failed: %s", dlerror());
    }
    if (!m->h_htp && !bundled_only && (m->h_htp = load_sphal("libQnnHtp.so"))) {
        m->h_sys = load_sphal("libQnnSystem.so");
        source = "device (sphal)";
    }
    if (!m->h_htp && !bundled_only && (m->h_htp = dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL))) {
        m->h_sys = dlopen("libQnnSystem.so", RTLD_NOW | RTLD_LOCAL);
        source = "device (public)";
    }
    if (!m->h_htp) {
        m->h_rpc = dlopen("libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
        if (!m->h_rpc) m->h_rpc = bundled("libcdsprpc.so");
        if (!m->h_rpc) {
            LOGW("npu: no device QNN and libcdsprpc not loadable: %s", dlerror());
            return false;
        }
        // 既知の SoC は該当する世代だけをロードする。判別不能時は全世代に対応する。
        for (int v : {81, 79, 75, 73}) {
            if (generation && generation != v) continue;
            std::string name = "libQnnHtpV" + std::to_string(v) + "Stub.so";
            if (void *stub = bundled(name.c_str())) m->stubs.push_back(stub);
            else LOGD("npu: stub %s: %s", name.c_str(), dlerror());
        }
        LOGI("npu: bundled HTP generation=%d stubs=%zu path=%s", generation, m->stubs.size(), lib.c_str());
        m->h_htp = bundled("libQnnHtp.so");
        source = "bundled";
    }
    // 同梱の libQnnSystem の DLC とシステム用 API は各 2.x バックエンドと互換性がある。
    if (!m->h_sys) m->h_sys = bundled("libQnnSystem.so", RTLD_LOCAL);
    if (!m->h_sys || !m->h_htp) {
        LOGW("npu: dlopen failed: %s", dlerror());
        return false;
    }
    LOGI("npu: QNN runtime: %s", source);
    // FastRPC は ADSP_LIBRARY_PATH から DSP 用の Skel を探す。
    // Stub と同じリリースの Skel が必要なので、その場所を先に調べる。
    {
        const char *dev = "/vendor/lib/rfsa/adsp;/vendor/dsp/cdsp;/odm/lib/rfsa/adsp;/system/lib/rfsa/adsp;/dsp";
        std::string adsp = !strcmp(source, "bundled") ? lib + ";" + dev
                                                      : std::string(dev) + ";" + lib;
        if (const char *old = getenv("ADSP_LIBRARY_PATH")) {
            m->had_adsp = true;
            m->old_adsp = old;
        }
        m->changed_adsp = setenv("ADSP_LIBRARY_PATH", adsp.c_str(), 1) == 0;
    }
    auto getSys = (Qnn_ErrorHandle_t(*)(const QnnSystemInterface_t ***, uint32_t *))dlsym(
        m->h_sys, "QnnSystemInterface_getProviders");
    auto getQnn = (Qnn_ErrorHandle_t(*)(const QnnInterface_t ***, uint32_t *))dlsym(m->h_htp,
                                                                                    "QnnInterface_getProviders");
    if (!getSys || !getQnn) return false;
    const QnnSystemInterface_t **sp = nullptr;
    uint32_t sn = 0;
    if (getSys(&sp, &sn) != QNN_SUCCESS || !sn) return false;
    for (uint32_t i = 0; i < sn; i++)
        if (sp[i]->systemApiVersion.major == QNN_SYSTEM_API_VERSION_MAJOR &&
            (!m->sys || sp[i]->systemApiVersion.minor > m->sys->systemApiVersion.minor))
            m->sys = sp[i];
    const QnnInterface_t **qp = nullptr;
    uint32_t qn = 0;
    if (getQnn(&qp, &qn) != QNN_SUCCESS || !qn) return false;
    // 同じメジャー版では構造体の先頭に互換性があり、ここで使う関数はすべて 2.0 から存在する。
    for (uint32_t i = 0; i < qn; i++)
        if (qp[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
            (!m->qnn || qp[i]->apiVersion.coreApiVersion.minor > m->qnn->apiVersion.coreApiVersion.minor))
            m->qnn = qp[i];
    if (!m->sys || !m->qnn) {
        LOGW("npu: interface version mismatch");
        return false;
    }
    const auto &q = m->qnn->QNN_INTERFACE_VER_NAME;
    const auto &s = m->sys->QNN_SYSTEM_INTERFACE_VER_NAME;

    q.logCreate(qnn_log, g_kamifg_verbose ? QNN_LOG_LEVEL_INFO : QNN_LOG_LEVEL_WARN, &m->log);
    const bool device_rt = strcmp(source, "bundled") != 0;
    if (q.backendCreate(m->log, nullptr, &m->backend) != QNN_SUCCESS) {
        LOGW("npu: backendCreate failed");
        if (device_rt && retry_bundled) *retry_bundled = true;
        return false;
    }
    if (q.deviceCreate && q.deviceCreate(m->log, nullptr, &m->device) != QNN_SUCCESS) {
        LOGW("npu: deviceCreate failed");
        if (device_rt && retry_bundled) *retry_bundled = true;
        return false;
    }

    // KamiFG 独自の KFlowNet を QNN グラフとして構築する。
    std::string model_path = model_path_for("kflow_v1.kfm");
    std::vector<uint8_t> kfm;
    if (!read_all(model_path.c_str(), kfm) || kfm.size() < 24 || memcmp(kfm.data(), "KFM1", 4)) {
        LOGW("npu: model %s missing or invalid", model_path.c_str());
        return false;
    }
    (void)model_choice;
    char cache_path[512] = {0};
    if (!cache_dir.empty())
        snprintf(cache_path, sizeof(cache_path), "%s/kamifg_kflow_%016llx_b%u.%u.ctx", cache_dir.c_str(),
                 (unsigned long long)fnv1a(kfm.data(), kfm.size()), m->qnn->apiVersion.backendApiVersion.major,
                 m->qnn->apiVersion.backendApiVersion.minor);

    // まず保存済みのコンテキストを読み込む。
    bool loaded = false;
    std::vector<uint8_t> bin;
    QnnSystemContext_Handle_t sysctx = nullptr;
    if (cache_path[0] && read_all(cache_path, bin) && s.systemContextCreate && s.systemContextGetBinaryInfo &&
        s.systemContextCreate(&sysctx) == QNN_SUCCESS) {
        const QnnSystemContext_BinaryInfo_t *bi = nullptr;
        Qnn_ContextBinarySize_t bisz = 0;
        if (s.systemContextGetBinaryInfo(sysctx, bin.data(), bin.size(), &bi, &bisz) == QNN_SUCCESS && bi) {
            const QnnSystemContext_GraphInfo_t *graphs = nullptr;
            uint32_t ng = 0;
            if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1) {
                graphs = bi->contextBinaryInfoV1.graphs;
                ng = bi->contextBinaryInfoV1.numGraphs;
            } else if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
                graphs = bi->contextBinaryInfoV2.graphs;
                ng = bi->contextBinaryInfoV2.numGraphs;
            } else {
                graphs = bi->contextBinaryInfoV3.graphs;
                ng = bi->contextBinaryInfoV3.numGraphs;
            }
            if (ng >= 1 && graphs) {
                const auto &g = graphs[0].graphInfoV1;  // 先頭部分は第 2 版・第 3 版でも共通。
                if (g.numGraphInputs == 2 && g.numGraphOutputs == 1 &&
                    q.contextCreateFromBinary(m->backend, m->device, nullptr, bin.data(), bin.size(), &m->context,
                                              nullptr) == QNN_SUCCESS &&
                    q.graphRetrieve(m->context, g.graphName, &m->graph) == QNN_SUCCESS) {
                    bool first_img = tv1(g.graphInputs[0]).dimensions[3] == 6;
                    m->in.set(g.graphInputs[first_img ? 0 : 1]);
                    m->in2.set(g.graphInputs[first_img ? 1 : 0]);
                    m->out.set(g.graphOutputs[0]);
                    m->graph_name = g.graphName;
                    loaded = true;
                    LOGI("npu: loaded cached context %s", cache_path);
                }
            }
        }
        s.systemContextFree(sysctx);
        if (!loaded) {
            unlink(cache_path);
            if (m->context) {
                q.contextFree(m->context, nullptr);
                m->context = nullptr;
            }
        }
    }

    // 保存済みのコンテキストが使えない場合は重みからグラフを構築し、端末上で確定して保存する。
    if (!loaded) {
        if (!device_rt && !(m->h_prepare = bundled("libQnnHtpPrepare.so")))
            LOGW("npu: HtpPrepare: %s", dlerror());
        if (q.contextCreate(m->backend, m->device, nullptr, &m->context) != QNN_SUCCESS) return false;
        double tb = now_ms();
        if (!build_kflow(m, kfm)) {
            LOGW("npu: KFlowNet graph construction failed");
            return false;
        }
        double tf = now_ms();
        if (q.graphFinalize(m->graph, nullptr, nullptr) != QNN_SUCCESS) {
            LOGW("npu: graphFinalize failed");
            return false;
        }
        LOGI("npu: KFlowNet built in %.0f ms, finalized in %.0f ms", tf - tb, now_ms() - tf);
        Qnn_ContextBinarySize_t need = 0, wrote = 0;
        if (cache_path[0] && q.contextGetBinarySize && q.contextGetBinarySize(m->context, &need) == QNN_SUCCESS &&
            need > 0) {
            std::vector<uint8_t> out(need);
            if (q.contextGetBinary(m->context, out.data(), need, &wrote) == QNN_SUCCESS && wrote > 0 &&
                write_all(cache_path, out.data(), wrote))
                LOGI("npu: cached context (%llu bytes)", (unsigned long long)wrote);
        }
    }

    // 入出力は半精度の NHWC 形式。入力は [1,H,W,6]、出力は [1,H/2,W/2,5]。
    const auto &iv = tv1(m->in.t), &ov = tv1(m->out.t);
    if (iv.rank != 4 || ov.rank != 4 || iv.dimensions[3] != 6 || ov.dimensions[3] != 5 ||
        iv.dataType != QNN_DATATYPE_FLOAT_16 || ov.dataType != QNN_DATATYPE_FLOAT_16) {
        LOGW("npu: unexpected io");
        return false;
    }
    info_.h = (int)iv.dimensions[1];
    info_.w = (int)iv.dimensions[2];
    info_.cin = 6;
    info_.oh = (int)ov.dimensions[1];
    info_.ow = (int)ov.dimensions[2];
    info_.cout = 5;
    info_.in_bytes = tensor_elems(m->in.t) * 2;
    info_.prior_bytes = tensor_elems(m->in2.t) * 2;
    info_.out_bytes = tensor_elems(m->out.t) * 2;
    // 動きは中間時刻から各フレームへの変位を出力画素単位で表す。マスクはフレーム A の重み。
    layout_ = NpuLayout{};
    layout_.mask_ch = 4;
    LOGI("npu: KFlowNet in %dx%d -> out %dx%d", info_.w, info_.h, info_.ow, info_.oh);

    // 電力制御の初期化
    QnnDevice_Infrastructure_t infra = nullptr;
    if (q.deviceGetInfrastructure && q.deviceGetInfrastructure(&infra) == QNN_SUCCESS && infra) {
        auto *hi = (QnnHtpDevice_Infrastructure_t *)infra;
        if (hi->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
            m->perf = hi->perfInfra;
            if (m->perf.createPowerConfigId && m->perf.createPowerConfigId(0, 0, &m->power_id) == QNN_SUCCESS)
                m->have_power = true;
        }
    }
    impl_ = pending.release();
    set_perf(perf);
    return true;
}

void NpuFlow::set_perf(int perf) {
    std::lock_guard<std::mutex> lk(run_mu_);
    if (perf == active_perf_) return;
    Impl *m = impl_;
    if (!m || !m->have_power || !m->perf.setPowerConfig) return;
    QnnHtpPerfInfrastructure_PowerConfig_t dcvs{};
    dcvs.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
    auto &d = dcvs.dcvsV3Config;
    d.setDcvsEnable = 1;
    d.contextId = m->power_id;
    d.setSleepLatency = 1;
    d.setBusParams = 1;
    d.setCoreParams = 1;
    d.setSleepDisable = 0;
    d.sleepDisable = 0;
    QnnHtpPerfInfrastructure_PowerConfig_t rpc_lat{}, rpc_poll{};
    rpc_lat.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_CONTROL_LATENCY;
    rpc_poll.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
    const QnnHtpPerfInfrastructure_PowerConfig_t *list[4] = {&dcvs, nullptr, nullptr, nullptr};
    if (perf <= FG_NPU_EFFICIENT) {
        d.dcvsEnable = 1;
        d.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_ADJUST_UP_DOWN;
        d.sleepLatency = 1000;
        d.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_SVS;
        d.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_NOM;
        d.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_TURBO;
        d.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_SVS;
        d.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_NOM;
        d.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_TURBO;
    } else if (perf == FG_NPU_BALANCED) {
        d.dcvsEnable = 1;
        d.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
        d.sleepLatency = 200;
        d.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_NOM;
        d.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_TURBO;
        d.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        d.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_NOM;
        d.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_TURBO;
        d.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        rpc_lat.rpcControlLatencyConfig = 100;
        list[1] = &rpc_lat;
    } else {
        d.dcvsEnable = 0;
        d.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
        d.sleepLatency = 40;
        d.busVoltageCornerMin = d.busVoltageCornerTarget = d.busVoltageCornerMax =
            DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        d.coreVoltageCornerMin = d.coreVoltageCornerTarget = d.coreVoltageCornerMax =
            DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
        rpc_lat.rpcControlLatencyConfig = 100;
        rpc_poll.rpcPollingTimeConfig = 9999;
        list[1] = &rpc_lat;
        list[2] = &rpc_poll;
    }
    // バーストで有効にした RPC ポーリングは省電力へ移る際に明示的に止める。
    if (perf != FG_NPU_BURST && active_perf_ == FG_NPU_BURST) {
        rpc_poll.rpcPollingTimeConfig = 0;
        list[2] = &rpc_poll;
    }
    if (perf == FG_NPU_EFFICIENT && active_perf_ > FG_NPU_EFFICIENT) {
        rpc_lat.rpcControlLatencyConfig = 1000;
        list[1] = &rpc_lat;
    }
    Qnn_ErrorHandle_t rc = m->perf.setPowerConfig(m->power_id, list);
    if (rc != QNN_SUCCESS && list[1]) {
        // 付加的な RPC 設定を受け付けない実装でも、電圧とスリープ設定は反映する。
        const QnnHtpPerfInfrastructure_PowerConfig_t *basic[] = {&dcvs, nullptr};
        rc = m->perf.setPowerConfig(m->power_id, basic);
    }
    if (rc == QNN_SUCCESS) active_perf_ = perf;
    LOGI("npu: power profile %d rc=%llu", perf, (unsigned long long)rc);
}

bool NpuFlow::run(const void *in, const void *prior, void *out, float *ms) {
    if (!ready()) return false;
    std::lock_guard<std::mutex> lk(run_mu_);
    Impl *m = impl_;
    Qnn_Tensor_t ti[2] = {m->in.t, m->in2.t}, to = m->out.t;
    tv1(ti[0]).clientBuf = {const_cast<void *>(in), (uint32_t)info_.in_bytes};
    tv1(ti[1]).clientBuf = {const_cast<void *>(prior), (uint32_t)info_.prior_bytes};
    tv1(to).clientBuf = {out, (uint32_t)info_.out_bytes};
    double t0 = now_ms();
    Qnn_ErrorHandle_t rc = m->qnn->QNN_INTERFACE_VER_NAME.graphExecute(m->graph, ti, 2, &to, 1, nullptr, nullptr);
    if (ms) *ms = (float)(now_ms() - t0);
    if (rc != QNN_SUCCESS) {
        LOGW("npu: graphExecute rc=%llu", (unsigned long long)rc);
        return false;
    }
    return true;
}

// 動き推定の信頼性を確認する。
// 復号方法は初期化時に固定する。両フレームを中間時刻に合わせて変形し、
// 動きなしと仮定した場合より明確に一致度が上がるかをゲームごとに確認する。
// 改善しない場合は GPU の推定だけを使い、NPU の消費電力を抑える。
namespace {

inline float h2f_(uint16_t h) {
    _Float16 v;
    memcpy(&v, &h, 2);
    return (float)v;
}

inline float luma_at(const uint8_t *in8, int w, int h, int frame, float x, float y) {
    const uint16_t *in = (const uint16_t *)in8;  // 半精度の NHWC 配列 [H][W][6]
    x = fminf(fmaxf(x, 0.f), (float)w - 1.001f);
    y = fminf(fmaxf(y, 0.f), (float)h - 1.001f);
    int x0 = (int)x, y0 = (int)y;
    float fx = x - x0, fy = y - y0;
    auto px = [&](int xx, int yy) {
        const uint16_t *p = in + ((size_t)yy * w + xx) * 6 + frame * 3;
        return h2f_(p[0]) * 0.2126f + h2f_(p[1]) * 0.7152f + h2f_(p[2]) * 0.0722f;
    };
    float a = px(x0, y0) * (1 - fx) + px(x0 + 1, y0) * fx;
    float c = px(x0, y0 + 1) * (1 - fx) + px(x0 + 1, y0 + 1) * fx;
    return a * (1 - fy) + c * fy;
}

} // 無名名前空間の終端

static inline float h2f(uint16_t h) {
    _Float16 v;
    memcpy(&v, &h, 2);
    return (float)v;
}

static int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// メニューや読み込み中の映像だけで判断しないよう、不採用でも同じセッション内で数回再評価する。
void NpuFlow::maybe_recheck() {
    if (!calibrated_.load() || trusted_.load()) return;
    std::lock_guard<std::mutex> lk(cal_mu_);
    if (rechecks_ >= 4 || !untrusted_t_ || mono_ns() - untrusted_t_ < 45000000000LL) return;
    rechecks_++;
    cal_err_[0] = 0;
    cal_zero_ = 0;
    cal_pairs_ = 0;
    cal_seen_ = 0;
    untrusted_t_ = 0;
    calibrated_ = false;
    LOGI("npu: trust check again (%d/4)", rechecks_);
}

void NpuFlow::calibrate(const uint8_t *in, const uint8_t *out) {
    if (calibrated_.load() || !ready()) return;
    std::lock_guard<std::mutex> lk(cal_mu_);
    if (!g_cfg.npu_auto || g_cfg.engine == FG_ENGINE_NPU) {
        // 自動選択が無効な場合と NPU 専用モードでは常に NPU を使う。
        trusted_ = true;
        calibrated_ = true;
        LOGI("npu: %s -> NPU flow always active", g_cfg.npu_auto ? "NPU engine selected" : "automatic NPU/GPU choice off");
        return;
    }
    const int w = info_.w, h = info_.h, ow = info_.ow, oh = info_.oh;
    const float sx = (float)w / ow, sy = (float)h / oh;
    const uint16_t *o16 = (const uint16_t *)out;
    double err = 0, zero = 0;
    int ns = 0;
    for (int y = 6; y < h - 6; y += 5)
        for (int x = 6; x < w - 6; x += 5) {
            int ox = std::min(ow - 1, (int)(x / sx)), oy = std::min(oh - 1, (int)(y / sy));
            const uint16_t *px = o16 + ((size_t)oy * ow + ox) * 5;
            float v[4] = {h2f(px[0]) * sx, h2f(px[1]) * sy, h2f(px[2]) * sx, h2f(px[3]) * sy};
            float a = luma_at(in, w, h, 0, x + v[0], y + v[1]);
            float b = luma_at(in, w, h, 1, x + v[2], y + v[3]);
            err += fabsf(a - b);
            zero += fabsf(luma_at(in, w, h, 0, x, y) - luma_at(in, w, h, 1, x, y));
            ns++;
        }
    if (!ns) return;
    cal_seen_++;
    double zmean = zero / ns;
    if (zmean < 0.012) {
        if (cal_seen_ > 600) {  // ほぼ静止したゲームでは既定で推定結果を採用する。
            trusted_ = true;
            calibrated_ = true;
        }
        return;
    }
    cal_err_[0] += err / ns;
    cal_zero_ += zmean;
    // 起動直後のメニューや読み込み画面だけで不採用になるのを避け、動きのある組を従来の 6 組から 16 組に増やす。
    if (++cal_pairs_ < 16) return;
    double ratio = cal_err_[0] / cal_zero_;
    trusted_ = ratio < 0.8;
    calibrated_ = true;
    untrusted_t_ = trusted_ ? 0 : mono_ns();
    LOGI("npu: trust check err/zero=%.3f over %d moving pairs -> %s", ratio, cal_pairs_,
         trusted_ ? "NPU flow active" : "NOT trusted (GPU flow only)");
}
