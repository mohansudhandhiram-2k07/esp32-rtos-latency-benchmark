#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"         // for IRAM AND DRAM attribute
#include "esp_rom_sys.h"
#include "esp_err.h"
#include "soc/gpio_struct.h"  // for direct accsess of gpio pins of esp32

// --- HARDWARE BINDINGS ---
#define LOOPBACK_PIN GPIO_NUM_27 
#define PIPELINE_SAMPLES 10000    // sample population of 10000

DRAM_ATTR uint32_t hal_cycles[PIPELINE_SAMPLES];    //DRAM to prevent cache misses
DRAM_ATTR uint32_t raw_cycles[PIPELINE_SAMPLES];
DRAM_ATTR uint32_t isr_cycles[PIPELINE_SAMPLES];

volatile uint32_t t_trigger = 0;
volatile uint32_t t_isr_exec = 0;
volatile bool isr_fired = false;

static inline uint32_t __attribute__((always_inline)) get_ccount(void) {
    uint32_t ccount;
    __asm__ __volatile__("rsr.ccount %0" : "=a"(ccount)); 
    return ccount;
}

// --- INTERRUPT SERVICE ROUTINE ---
static void IRAM_ATTR gpio_isr_handler(void* arg) {
    t_isr_exec = get_ccount(); 
    isr_fired = true;          
}

// --- HARDWARE PROFILING ---
IRAM_ATTR void execute_polled_benchmark(void) {
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

    gpio_set_level(LOOPBACK_PIN, 0);
    esp_rom_delay_us(10);

    portENTER_CRITICAL(&mux); 
    for (uint32_t i = 0; i < PIPELINE_SAMPLES; i++) {
        uint32_t t_start = get_ccount();
        gpio_set_level(LOOPBACK_PIN, 1);
        uint32_t t_end = get_ccount();
        hal_cycles[i] = (t_end - t_start);
        gpio_set_level(LOOPBACK_PIN, 0); 
    }
    portEXIT_CRITICAL(&mux);

    // direct write to registers and simple subraction to find latency
    portENTER_CRITICAL(&mux);
    for (uint32_t i = 0; i < PIPELINE_SAMPLES; i++) {
        uint32_t t_start = get_ccount();
        GPIO.out_w1ts = (1 << LOOPBACK_PIN); 
        uint32_t t_end = get_ccount();
        raw_cycles[i] = (t_end - t_start);
        GPIO.out_w1tc = (1 << LOOPBACK_PIN); 
    }
    portEXIT_CRITICAL(&mux);
}

// --- ISR PROFILING ---
IRAM_ATTR void execute_isr_benchmark(void) {
    uint32_t dropped_interrupts = 0;

    for (uint32_t i = 0; i < PIPELINE_SAMPLES; i++) {
        isr_fired = false;
        
        GPIO.out_w1tc = (1 << LOOPBACK_PIN);
        esp_rom_delay_us(2); // Wait for APB sync

        // Memory barrier to prevent compiler reordering before timestamp
        __sync_synchronize(); 
        
        t_trigger = get_ccount();
        GPIO.out_w1ts = (1 << LOOPBACK_PIN); 
        
        uint32_t timeout_start = get_ccount();
        bool timeout_tripped = false;
        
        while(!isr_fired) { 
            if ((get_ccount() - timeout_start) > 240000) {        //Avoids infinite hangs if ISR dies. It wad really frustrating!
                timeout_tripped = true;
                break; 
            }
        } 
        
        if (timeout_tripped) {
            dropped_interrupts++;
            GPIO.out_w1tc = (1 << LOOPBACK_PIN);
            break; 
        } else {
            isr_cycles[i] = (t_isr_exec - t_trigger);
        }
        
        GPIO.out_w1tc = (1 << LOOPBACK_PIN);
        esp_rom_delay_us(5); 
    }

    if (dropped_interrupts > 0) {
        printf("\nWARNING: Hardware Failure! Interrupt line is dead.\n");
    }
}

// FPU STATISTICS to find variance
void calculate_pipeline_statistics(const uint32_t* cycle_data, size_t num_samples, float* out_mean, float* out_variance) {
    uint64_t sum = 0;
    for (size_t i = 0; i < num_samples; i++) sum += cycle_data[i];
    *out_mean = (float)sum / (float)num_samples;

    float variance_sum = 0.0f;
    for (size_t i = 0; i < num_samples; i++) {
        float deviation = (float)cycle_data[i] - *out_mean;
        variance_sum += (deviation * deviation); 
    }
    *out_variance = variance_sum / (float)(num_samples - 1);
}

// --- PINNED CONTROL TASK ---
void benchmark_task(void *pvParameters) {
    
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_POSEDGE,
        .pin_bit_mask = (1ULL << LOOPBACK_PIN),
        .mode = GPIO_MODE_INPUT_OUTPUT, 
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    
    ESP_ERROR_CHECK(gpio_install_isr_service(0)); 
    ESP_ERROR_CHECK(gpio_isr_handler_add(LOOPBACK_PIN, gpio_isr_handler, NULL));

    printf("\nBooting Profiler with Strict Core 1 Affinity...\n");

    while(1) {
        gpio_intr_disable(LOOPBACK_PIN);
        execute_polled_benchmark();

        gpio_intr_enable(LOOPBACK_PIN);
        execute_isr_benchmark();

        float hal_mean, hal_var, raw_mean, raw_var, isr_mean, isr_var;
        calculate_pipeline_statistics(hal_cycles, PIPELINE_SAMPLES, &hal_mean, &hal_var);
        calculate_pipeline_statistics(raw_cycles, PIPELINE_SAMPLES, &raw_mean, &raw_var);
        calculate_pipeline_statistics(isr_cycles, PIPELINE_SAMPLES, &isr_mean, &isr_var);

        printf("\n--- LATENCY BENCHMARK MATRIX ---\n");
        printf("HAL Wrapper  -> Mean: %6.2f cycles | Variance: %6.2f\n", hal_mean, hal_var);
        printf("Raw Register -> Mean: %6.2f cycles | Variance: %6.2f\n", raw_mean, raw_var);
        printf("ISR Context  -> Mean: %6.2f cycles | Variance: %6.2f\n", isr_mean, isr_var);
        printf("--------------------------------\n");

        vTaskDelay(pdMS_TO_TICKS(3000)); 
    }
}

void app_main(void) {
    // Rip control away from Core 0 and pin our entire benchmarking logic to Core 1 (APP_CPU)
    // Priority 5 ensures we aren't preempted by standard OS background noise.
    xTaskCreatePinnedToCore(
        benchmark_task, 
        "benchmark_task", 
        4096, 
        NULL, 
        5, 
        NULL, 
        1 // CORE 1 STRICT AFFINITY
    );
}
