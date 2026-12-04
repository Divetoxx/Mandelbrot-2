#ifndef UNICODE
#define UNICODE
#endif

#include <windows.h>
#include <dwmapi.h>
#include <vector>
#include <cmath>
#include <thread>
#include <mutex>
#include <atomic>
#include <fstream>
#include <string>
#include <iostream>
#include <iomanip>
#include <gmp.h>
#include <mpfr.h>

const int WIDTH = 1000;
const int HEIGHT = 1000;
const int SS_W = 2000;
const int SS_H = 2000;
const int PALETTE_SIZE = 1024;
const mpfr_prec_t MPFR_BITS = 1000;

struct FractalParams { 
    double step_d;
    std::string center_re_str; 
    std::string center_im_str;
    std::string size_str;
    uint32_t iter_max; 
};

struct ComplexDouble {
    double re;
    double im;
};

std::mutex g_params_mutex;
FractalParams g_params;
std::atomic<bool> g_abort{false};
HANDLE g_render_event;
uint32_t g_ss_buffer[SS_W * SS_H];

void generate_full_palette(RGBQUAD* pal) {
    const double pi = 3.141592653589793;
    for (int i = 0; i < PALETTE_SIZE; i++) {
        double angle = (2.0 * pi * i) / (double)PALETTE_SIZE;
        pal[i].rgbRed      = (uint8_t)(127.0 + 127.0 * std::sin(angle * 4));
        pal[i].rgbBlue     = (uint8_t)(127.0 + 127.0 * std::cos(angle * 4));
        pal[i].rgbGreen    = (uint8_t)(127.0 + 127.0 * std::sin(angle * 4));
        pal[i].rgbReserved = 0;
    }
}


void thread_palette_rotator(HDC hdc_win, HDC hdc_m, RGBQUAD* pixels) {
    RGBQUAD pal[PALETTE_SIZE];
    generate_full_palette(pal);
    std::vector<RGBQUAD> color_cache(500001);
    float offset = 0;

    unsigned int num_threads = std::thread::hardware_concurrency();
    if (num_threads == 0) num_threads = 4;

    while (true) {
        for (int i = 0; i <= 500000; ++i) {
            if (i >= 500000) {
                color_cache[i] = {255, 255, 255, 0};
            } else {
                int idx = (int)(500000 - i + (int)offset) % PALETTE_SIZE;
                if (idx < 0) idx += PALETTE_SIZE;
                color_cache[i] = pal[idx];
            }
        }

        std::atomic<int> current_y{0};
        std::vector<std::thread> workers;
        workers.reserve(num_threads);

        for (unsigned int t = 0; t < num_threads; ++t) {
            workers.emplace_back([&]() {
                while (true) {
                    int y = current_y++;
                    if (y >= HEIGHT) break;

                    for (int x = 0; x < WIDTH; ++x) {
                        uint32_t i0 = g_ss_buffer[(y * 2 + 0) * SS_W + (x * 2 + 0)];
                        uint32_t i1 = g_ss_buffer[(y * 2 + 0) * SS_W + (x * 2 + 1)];
                        uint32_t i2 = g_ss_buffer[(y * 2 + 1) * SS_W + (x * 2 + 0)];
                        uint32_t i3 = g_ss_buffer[(y * 2 + 1) * SS_W + (x * 2 + 1)];

                        RGBQUAD c0 = color_cache[i0];
                        RGBQUAD c1 = color_cache[i1];
                        RGBQUAD c2 = color_cache[i2];
                        RGBQUAD c3 = color_cache[i3];

                        uint32_t r = (uint32_t)c0.rgbRed   + c1.rgbRed   + c2.rgbRed   + c3.rgbRed;
                        uint32_t g = (uint32_t)c0.rgbGreen + c1.rgbGreen + c2.rgbGreen + c3.rgbGreen;
                        uint32_t b = (uint32_t)c0.rgbBlue  + c1.rgbBlue  + c2.rgbBlue  + c3.rgbBlue;

                        int pix_idx = y * WIDTH + x;
                        pixels[pix_idx].rgbRed   = (uint8_t)(r >> 2);
                        pixels[pix_idx].rgbGreen = (uint8_t)(g >> 2);
                        pixels[pix_idx].rgbBlue  = (uint8_t)(b >> 2);
                        pixels[pix_idx].rgbReserved = 0;
                    }
                }
            });
        }

        for (auto &worker : workers) {
            if (worker.joinable()) worker.join();
        }

        offset -= 1.0f;
        if (offset < 0) offset += PALETTE_SIZE;
        BitBlt(hdc_win, 0, 0, WIDTH, HEIGHT, hdc_m, 0, 0, SRCCOPY);
        DwmFlush();
    }
}


void thread_mandelbrot_calc() {
    std::vector<ComplexDouble> ref_orbit_double;
    std::vector<ComplexDouble> coeff_A;
    std::vector<ComplexDouble> coeff_B;
    std::vector<double> rad_R;

    unsigned int num_threads = std::thread::hardware_concurrency();
    if (num_threads == 0) num_threads = 4;

    while (true) {
        WaitForSingleObject(g_render_event, INFINITE);
        ResetEvent(g_render_event);
        g_abort = false;
        FractalParams p;
        { std::lock_guard<std::mutex> lock(g_params_mutex); p = g_params; }
        
        mpfr_t rx, ry, zr, zi, zr2, zi2, tmp, sz, st;
        mpfr_inits2(MPFR_BITS, rx, ry, zr, zi, zr2, zi2, tmp, sz, st, NULL);
        mpfr_set_str(rx, p.center_re_str.c_str(), 10, MPFR_RNDN);
        mpfr_set_str(ry, p.center_im_str.c_str(), 10, MPFR_RNDN);
        mpfr_set_str(sz, p.size_str.c_str(), 10, MPFR_RNDN);
        mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
        
        uint32_t allocated_size = p.iter_max + 200;
        ref_orbit_double.clear();
        ref_orbit_double.reserve(allocated_size);
        coeff_A.assign(allocated_size, {1.0, 0.0});
        coeff_B.assign(allocated_size, {0.0, 0.0});
        rad_R.assign(allocated_size, 2.0);
        
        mpfr_set_ui(zr, 0, MPFR_RNDN);
        mpfr_set_ui(zi, 0, MPFR_RNDN);
        mpfr_set_ui(zr2, 0, MPFR_RNDN);
        mpfr_set_ui(zi2, 0, MPFR_RNDN);
        
        for (uint32_t iter = 0; iter < allocated_size - 1; ++iter) {
            ComplexDouble z{mpfr_get_d(zr, MPFR_RNDN), mpfr_get_d(zi, MPFR_RNDN)};
            ref_orbit_double.push_back(z);
            mpfr_mul(tmp, zr, zi, MPFR_RNDN);
            mpfr_mul_ui(zi, tmp, 2, MPFR_RNDN);
            mpfr_add(zi, zi, ry, MPFR_RNDN);
            mpfr_sub(zr, zr2, zi2, MPFR_RNDN);
            mpfr_add(zr, zr, rx, MPFR_RNDN);
            mpfr_mul(zr2, zr, zr, MPFR_RNDN);
            mpfr_mul(zi2, zi, zi, MPFR_RNDN);
            mpfr_add(tmp, zr2, zi2, MPFR_RNDN);
            if (mpfr_cmp_d(tmp, 4000.0) >= 0) {
                break; 
            }
        }
        ref_orbit_double.push_back({mpfr_get_d(zr, MPFR_RNDN), mpfr_get_d(zi, MPFR_RNDN)});
        uint32_t max_valid_ref_iter = static_cast<uint32_t>(ref_orbit_double.size());
        
        double ref_rec_d = mpfr_get_d(rx, MPFR_RNDN);
        double ref_imc_d = mpfr_get_d(ry, MPFR_RNDN);
        double ss_step_d = p.step_d;
        double limit_epsilon_squared;
        
        mpfr_exp_t current_binary_exp = mpfr_get_exp(st);
        limit_epsilon_squared = 1e-30;

        mpfr_clears(rx, ry, zr, zi, zr2, zi2, tmp, sz, st, NULL);
        
        std::vector<double> aS_squared(max_valid_ref_iter, 0.0);
        for (size_t i = 0; i < max_valid_ref_iter; ++i) {
            double r2 = ref_orbit_double[i].re * ref_orbit_double[i].re + ref_orbit_double[i].im * ref_orbit_double[i].im;
            aS_squared[i] = (r2 < 4.0) ? r2 : 0.0;
        }
        
        const int loop_limit = std::min(static_cast<int>(p.iter_max), static_cast<int>(max_valid_ref_iter) - 105);

        {
            std::atomic<int> current_i{0};
            std::vector<std::thread> BLA_workers;
            BLA_workers.reserve(num_threads);

            for (unsigned int t = 0; t < num_threads; ++t) {
                BLA_workers.emplace_back([&]() {
                    while (true) {
                        int i = current_i++;
                        if (i >= loop_limit) break;

                        double min_r2 = 4.0;
                        for (int k = 0; k < 100; ++k) {
                            if (i + k >= (int)max_valid_ref_iter) break;
                            if (aS_squared[i + k] < min_r2) min_r2 = aS_squared[i + k];
                        }
                        rad_R[i] = std::sqrt(min_r2); 
                        
                        for (int k = 0; k < 100; ++k) {
                            if (i + k >= (int)max_valid_ref_iter) break;
                            double r_re = ref_orbit_double[i + k].re;
                            double r_im = ref_orbit_double[i + k].im;
                            double next_A_re = 2.0 * (r_re * coeff_A[i].re - r_im * coeff_A[i].im);
                            double next_A_im = 2.0 * (r_re * coeff_A[i].im + r_im * coeff_A[i].re);
                            double next_B_re = 2.0 * (r_re * coeff_B[i].re - r_im * coeff_B[i].im) + 1.0;
                            double next_B_im = 2.0 * (r_re * coeff_B[i].im + r_im * coeff_B[i].re);
                            coeff_A[i].re = next_A_re; coeff_A[i].im = next_A_im;
                            coeff_B[i].re = next_B_re; coeff_B[i].im = next_B_im;
                        }
                    }
                });
            }
            for (auto &worker : BLA_workers) {
                if (worker.joinable()) worker.join();
            }
        }

        const ComplexDouble* ref_ptr = ref_orbit_double.data();

        {
            std::atomic<int> current_ss_y{0};
            std::vector<std::thread> render_workers;
            render_workers.reserve(num_threads);

            for (unsigned int t = 0; t < num_threads; ++t) {
                render_workers.emplace_back([&]() {
                    while (true) {
                        int ss_y = current_ss_y++;
                        if (ss_y >= SS_H || g_abort) break;

                        for (int ss_x = 0; ss_x < SS_W; ++ss_x) {
                            double delta_rec = (double)(ss_x - (SS_W / 2)) * ss_step_d;
                            double delta_imc = (double)((SS_H / 2) - ss_y) * ss_step_d;
                            uint32_t index = 0;    
                            double delta_re = 0.0; 
                            double delta_im = 0.0;
                            double z_re = 0.0;     
                            double z_im = 0.0;
                            uint32_t i = 0;
                            bool has_re_based = false; 
                            
                            while (i < p.iter_max) {
                                if ((z_re * z_re + z_im * z_im) >= 4000.0) {
                                    break;
                                }
                                if (index >= max_valid_ref_iter) {
                                    if (!has_re_based) {
                                        break;
                                    } else {
                                        double ld_cx = ref_rec_d + delta_rec;
                                        double ld_cy = ref_imc_d - delta_imc;
                                        while (i < p.iter_max && (z_re * z_re + z_im * z_im) < 4000.0) {
                                            double old_re = z_re;
                                            double old_im = z_im;
                                            z_re = old_re * old_re - old_im * old_im + ld_cx;
                                            z_im = 2.0 * old_re * old_im + ld_cy;
                                            i++;
                                        }
                                        break;
                                    }
                                }
                                
                                double eps_abs2 = delta_re * delta_re + delta_im * delta_im;
                                double limit_r2 = limit_epsilon_squared * rad_R[index] * rad_R[index];
                                
                                if (eps_abs2 < limit_r2 && (i + 100 < p.iter_max)) {
                                    double backup_deltaRe = delta_re; double backup_deltaIm = delta_im;
                                    int backup_refIdx = index;
                                    int backup_iter = i;
                                    double next_eps_re = (coeff_A[index].re * delta_re - coeff_A[index].im * delta_im) + 
                                                         (coeff_B[index].re * delta_rec - coeff_B[index].im * delta_imc);
                                    double next_eps_im = (coeff_A[index].re * delta_im + coeff_A[index].im * delta_re) + 
                                                         (coeff_B[index].re * delta_imc + coeff_B[index].im * delta_rec);
                                    delta_re = next_eps_re; delta_im = next_eps_im;
                                    index += 100; i += 100;
                                    z_re = ref_ptr[index].re + delta_re;
                                    z_im = ref_ptr[index].im + delta_im;
                                    if (z_re * z_re + z_im * z_im >= 4000.0) {
                                        delta_re = backup_deltaRe; delta_im = backup_deltaIm;
                                        index = backup_refIdx; i = backup_iter;
                                    } else {
                                        continue; 
                                    }
                                }
                                
                                if ((z_re * z_re + z_im * z_im) < eps_abs2) {
                                    index = 0; 
                                    delta_re = z_re;
                                    delta_im = z_im;
                                    has_re_based = true;
                                }
                                const double aa = 2.0 * ref_ptr[index].re + delta_re;
                                const double bb = 2.0 * ref_ptr[index].im + delta_im;
                                const double nextDeltaRe = aa * delta_re - bb * delta_im + delta_rec;
                                delta_im = aa * delta_im + bb * delta_re + delta_imc;
                                delta_re = nextDeltaRe;
                                index++;
                                i++;
                                z_re = ref_ptr[index].re + delta_re;
                                z_im = ref_ptr[index].im + delta_im;
                            }
                            g_ss_buffer[ss_y * SS_W + ss_x] = i;
                        }
                    }
                });
            }
            for (auto &worker : render_workers) {
                if (worker.joinable()) worker.join();
            }
        }
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            g_abort = true; 
            std::lock_guard<std::mutex> lock(g_params_mutex);
            
            mpfr_t cx, cy, sz, st, mx, my, clicked_x, clicked_y;
            mpfr_inits2(MPFR_BITS, cx, cy, sz, st, mx, my, clicked_x, clicked_y, NULL);
            mpfr_set_str(cx, g_params.center_re_str.c_str(), 10, MPFR_RNDN);
            mpfr_set_str(cy, g_params.center_im_str.c_str(), 10, MPFR_RNDN);
            mpfr_set_str(sz, g_params.size_str.c_str(), 10, MPFR_RNDN);
            mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
            
            double mouse_x_d = (double)((short)LOWORD(lp));
            double mouse_y_d = (double)((short)HIWORD(lp));
            double ss_mouse_x = mouse_x_d * 2.0;
            double ss_mouse_y = mouse_y_d * 2.0;
            
            mpfr_set_d(mx, ss_mouse_x - (double)(SS_W / 2), MPFR_RNDN);
            mpfr_set_d(my, (double)(SS_H / 2) - ss_mouse_y, MPFR_RNDN); 
            mpfr_mul(mx, mx, st, MPFR_RNDN);
            mpfr_mul(my, my, st, MPFR_RNDN);
            mpfr_add(clicked_x, cx, mx, MPFR_RNDN);
            mpfr_add(clicked_y, cy, my, MPFR_RNDN);
            
            if (msg == WM_LBUTTONDOWN) {
                mpfr_div_ui(sz, sz, 2, MPFR_RNDN);
            } else {
                mpfr_mul_ui(sz, sz, 2, MPFR_RNDN);
            }
            
            mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
            g_params.step_d = mpfr_get_d(st, MPFR_RNDN);
            
            char out_x[2048], out_y[2048], out_sz[2048];
            mpfr_snprintf(out_x, sizeof(out_x), "%.300Rf", clicked_x);
            mpfr_snprintf(out_y, sizeof(out_y), "%.300Rf", clicked_y);
            mpfr_snprintf(out_sz, sizeof(out_sz), "%.300Rf", sz);
            
            g_params.center_re_str = out_x;
            g_params.center_im_str = out_y;
            g_params.size_str = out_sz;
            
            mpfr_clears(cx, cy, sz, st, mx, my, clicked_x, clicked_y, NULL);
            SetEvent(g_render_event); 
            return 0;
        }
        
        case WM_KEYDOWN: {
            if (wp >= '1' && wp <= '9') {
                g_abort = true;
                std::lock_guard<std::mutex> lock(g_params_mutex);

                if (wp == '1') {
                    g_params.center_re_str = "-1.74919762896578937419423768162729211653261585574161734756645570271259437106847945278504682550816934045282325615313706";
                    g_params.center_im_str = "-0.0000004253077715244042272585501215924940115095651514128365051648578746521975467051762910002043554114332125868777767";
                    g_params.size_str  = "1.34e-113";
                }
                if (wp == '2') {
                    g_params.center_re_str = "-0.843233764530751513324611730003844788663891317894291476942";
                    g_params.center_im_str = "0.223818041558069959139898295480311440395574821870538878074";
                    g_params.size_str  = "2.66e-52";
                }
                if (wp == '3') {
                    g_params.center_re_str = "-0.12702288604303376058504940552835636145639339878096842408417373730142";
                    g_params.center_im_str = "-0.98728474138900681012772182210671973643707041031463043446236865072278";
                    g_params.size_str  = "6.18e-64";
                }
                if (wp == '4') {
                    g_params.center_re_str = "-1.028457781372052547774824579171003431968291180173";
                    g_params.center_im_str = "0.361463930751890432883338309925137437795829478445";
                    g_params.size_str  = "1.54e-44";
                }
                if (wp == '5') {
                    g_params.center_re_str = "-0.15442839513456910831154037876308585555456272675929093923317736690951731706018";
                    g_params.center_im_str = "-1.03085800899712293654735752953096561393078350295040719413811301714488479775376";
                    g_params.size_str  = "6.69e-70";
                }
                if (wp == '6') {
                    g_params.center_re_str = "-1.74994586497557459407526067070056751381831316047338915106921726371136286375";
                    g_params.center_im_str = "-0.00000008520885396046443347319097254729494707689652166633384350446916846";
                    g_params.size_str  = "2.76e-67";
                }
                if (wp == '7') {
                    g_params.center_re_str = "-1.768734266427178735337849504695613297946494032527666292312769508676679575046087006188446";
                    g_params.center_im_str = "-0.002008246336654891835199759666252538248655744929468663849355283252270560968554332442648";
                    g_params.size_str  = "3.6e-82";
                }
                if (wp == '8') {
                    g_params.center_re_str = "-1.7684538941684279965672180902693633805524885391481728037381829239312684040868602418851364617696621297501116153932475975042197615101826952900630450552523246829147523794234324149620578050685312315";
                    g_params.center_im_str = "-0.001976777233184135822412046752535357155984939730818282953557060957214685953353695374627966510869788729724534731426418901577585510105850055875080404252098443136091208998361862693990596739274884";
                    g_params.size_str  = "5.5e-178";
                }
                if (wp == '9') {
                    g_params.center_re_str = "-1.791959621773670199982760290285134234720014667536718700097404243921192099290972859161932776655100830775456601605748473596722";
                    g_params.center_im_str = "-0.000000023312033691689496911167858499844017387094859770101206660096067118261881158755536315752503308095675592884423100285669";
                    g_params.size_str  = "3.44e-119";
                }

                mpfr_t sz, st;
                mpfr_inits2(MPFR_BITS, sz, st, NULL);
                mpfr_set_str(sz, g_params.size_str.c_str(), 10, MPFR_RNDN);
                mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
                g_params.step_d = mpfr_get_d(st, MPFR_RNDN);
                mpfr_clears(sz, st, NULL);
                
                SetEvent(g_render_event);
                return 0;
            }
            
            if (wp == VK_UP || wp == VK_DOWN) {
                g_abort = true;
                std::lock_guard<std::mutex> lock(g_params_mutex);
                
                mpfr_t sz, st;
                mpfr_inits2(MPFR_BITS, sz, st, NULL);
                mpfr_set_str(sz, g_params.size_str.c_str(), 10, MPFR_RNDN);
                
                if (wp == VK_UP) {
                    mpfr_div_d(sz, sz, 1.05, MPFR_RNDN);
                } else if (wp == VK_DOWN) {
                    mpfr_mul_d(sz, sz, 1.05, MPFR_RNDN);
                }
                
                mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
                g_params.step_d = mpfr_get_d(st, MPFR_RNDN);
                
                char out_sz[2048]; 
                mpfr_snprintf(out_sz, sizeof(out_sz), "%.300Rf", sz);
                g_params.size_str = out_sz;
                
                mpfr_clears(sz, st, NULL);
                SetEvent(g_render_event);
                return 0;
            }
            
            if (wp == VK_RETURN) {
                std::lock_guard<std::mutex> lock(g_params_mutex);
                std::ofstream file("Mandelbrot.txt");
                if (file.is_open()) {
                    file << g_params.center_re_str << "\n" << g_params.center_im_str << "\n" << g_params.size_str << "\n";
                    file.close();
                }
                return 0;
            }
            
            if (wp == VK_BACK) {
                std::ifstream file("Mandelbrot.txt");
                if (file.is_open()) {
                    std::vector<std::string> lines; 
                    std::string line;
                    while (std::getline(file, line)) {
                        if (!line.empty()) lines.push_back(line);
                        if (lines.size() == 3) break;
                    }
                    file.close();
                    
                    if (lines.size() == 3) {
                        g_abort = true;
                        std::lock_guard<std::mutex> lock(g_params_mutex);
                        g_params.center_re_str = lines[0];
                        g_params.center_im_str = lines[1];
                        g_params.size_str  = lines[2];
                        
                        mpfr_t sz, st;
                        mpfr_inits2(MPFR_BITS, sz, st, NULL);
                        mpfr_set_str(sz, g_params.size_str.c_str(), 10, MPFR_RNDN);
                        mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
                        g_params.step_d = mpfr_get_d(st, MPFR_RNDN);
                        mpfr_clears(sz, st, NULL);
                        
                        SetEvent(g_render_event);
                    }
                }
                return 0;
            }
            break; 
        }
        
        case WM_DESTROY: 
            PostQuitMessage(0); 
            return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}



int main() {
    HINSTANCE inst = GetModuleHandle(NULL);
    WNDCLASS wc = {0};
    
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = inst;
    wc.hIcon         = LoadIcon(inst, MAKEINTRESOURCE(1));
    wc.lpszClassName = L"MandelClass";
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    RegisterClass(&wc);
    
    HWND hwnd = CreateWindowEx(
        0, L"MandelClass", 
        L"Mandelbrot set. MPFR + Perturbation. Pure C++11. Supersampling 2x2",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 
        CW_USEDEFAULT, CW_USEDEFAULT,
        WIDTH + 16, HEIGHT + 38, 
        NULL, NULL, inst, NULL
    );
    
    HDC hdc_win = GetDC(hwnd);
    HDC hdc_mem = CreateCompatibleDC(hdc_win);
    
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = WIDTH;
    bmi.bmiHeader.biHeight      = -HEIGHT;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    
    RGBQUAD* screen_pixels = nullptr;
    HBITMAP h_bmp = CreateDIBSection(hdc_mem, &bmi, DIB_RGB_COLORS, (void**)&screen_pixels, NULL, 0);
    SelectObject(hdc_mem, h_bmp);
    
    g_params.iter_max = 500000;
    g_params.center_re_str = "-1.74919762896578937419423768162729211653261585574161734756645570271259437106847945278504682550816934045282325615313706";
    g_params.center_im_str = "-0.0000004253077715244042272585501215924940115095651514128365051648578746521975467051762910002043554114332125868777767";
    g_params.size_str  = "1.34e-113";
    
    mpfr_t sz, st;
    mpfr_inits2(MPFR_BITS, sz, st, NULL);
    mpfr_set_str(sz, g_params.size_str.c_str(), 10, MPFR_RNDN);
    mpfr_div_ui(st, sz, SS_W, MPFR_RNDN);
    g_params.step_d = mpfr_get_d(st, MPFR_RNDN);
    mpfr_clears(sz, st, NULL);
    
    g_render_event = CreateEvent(NULL, TRUE, TRUE, NULL);
    
    std::thread(thread_mandelbrot_calc).detach();
    std::thread(thread_palette_rotator, hdc_win, hdc_mem, screen_pixels).detach();
    
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    
    return 0;
}
