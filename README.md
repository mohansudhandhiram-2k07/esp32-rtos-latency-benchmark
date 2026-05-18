# ESP32 Real-Time Data Ingestion Latency Benchmark
**Quantifying Clock Domain Bridge Penalties and FreeRTOS Context-Switch Overhead on the Xtensa LX6 Architecture.**

## 1.0 Abstract & Hardware Parameters
In Edge AI and TinyML applications—specifically high-frequency IIoT vibration analysis—deterministic data ingestion is a strict architectural constraint. Compute cycles wasted on Operating System (OS) overhead are cycles stolen directly from neural network inference matrices. 

This repository benchmarks the absolute physical latency of three distinct data ingestion architectures on the ESP32:
1. **Espressif HAL Wrapper** (`gpio_set_level`)
2. **Direct Memory-Mapped I/O** (Polled Register Pointers)
3. **Hardware-Driven Interrupts** (ISR Context Switching via FreeRTOS)

By forcing the silicon into a high-performance state and utilizing internal CPU cycle counters, this project isolates the exact execution cost of the FreeRTOS interrupt dispatcher and physical memory barriers.

**Hardware Specifications:**
* **Microcontroller:** ESP32 WROOM-32 (Dual-Core Xtensa LX6)
* **Core Frequency:** 240 MHz (Overriding the 160 MHz default power profile)
* **APB Bus Frequency:** 80 MHz
* **Framework:** ESP-IDF v5.5.3 (Bare-metal FreeRTOS)

## 2.0 Methodology & State Isolation
To achieve deterministic cycle counting without OS jitter or physical wire capacitance, the following physical and software boundaries were enforced:

* **Cycle-Exact Profiling:** Timings were extracted using the internal Xtensa special register (`rsr.ccount`), capturing exact pipeline execution steps rather than relying on standard microsecond timers.
* **Instruction Cache Pinning:** All benchmark loops and ISR handlers were forced into internal SRAM using the `IRAM_ATTR` tag to eliminate non-deterministic SPI Flash cache misses.
* **RTOS Muting:** Polled architectures were wrapped in `portENTER_CRITICAL` spin-locks to mask the FreeRTOS tick timer and prevent asynchronous OS preemption during execution.
* **Silicon Loopback Isolation:** External Dupont wires were eliminated. The diagnostic protocol utilized a Single-Pin Internal Silicon Loopback (`GPIO_MODE_INPUT_OUTPUT`) on GPIO 27 to bypass mechanical switch bounce, trace capacitance, and external noise.

## 3.0 Failure Analysis & Physical Debugging
During the engineering phase, software abstraction frequently masked physical hardware realities. The following failure states were encountered, isolated, and mitigated to achieve the final deterministic benchmark:

* **Failure 1: Task Watchdog Starvation (The Spin-Lock)**
  * *Condition:* A naked `while(!isr_fired)` loop was used to wait for the interrupt edge. When the physical layer failed, the infinite loop starved the FreeRTOS `IDLE0` task, triggering a hardware Watchdog panic and system reset.
  * *Resolution:* Implemented a strict 1 ms (240,000 cycle) failsafe timeout bounding box. If the edge is missed, the loop aborts and safely yields the CPU back to the scheduler.
* **Failure 2: The Strapping Pin Conflict**
  * *Condition:* Initial tests utilized GPIO 5. The software configured an internal pull-down resistor, but the ISR never fired.
  * *Root Cause:* GPIO 5 is an ESP32 strapping pin with a hardwired pull-up resistor on the WROOM-32 PCB used for SDIO timing during boot. The internal pull-down could not overcome the external pull-up, leaving the pin floating HIGH.
  * *Resolution:* The hardware matrix was shifted to general-purpose, unrestricted pins (GPIO 26/27).
* **Failure 3: Silent OS Allocation Failures & Cache Misses**
  * *Condition:* The `ESP_INTR_FLAG_IRAM` flag was passed to force the ISR into internal RAM, but the HAL wrapper variance spiked massively (σ² > 2,200). 
  * *Root Cause:* The FreeRTOS dispatcher lacked contiguous internal memory and silently aborted the ISR installation. The variance spike was caused by the CPU suffering a massive Instruction Cache Miss as it fetched the HAL wrapper from the external SPI Flash chip over the SPI bus.
  * *Resolution:* Reverted to default OS memory allocation and wrapped all hardware configuration calls in strict `ESP_ERROR_CHECK()` macros to guarantee fatal OS panics on failed allocations.
* **Failure 4: State Contamination (Interrupt Storms)**
  * *Condition:* The interrupt line died permanently after the first benchmark phase.
  * *Root Cause:* Violently toggling the trigger pin 20,000 times inside a `portENTER_CRITICAL` block masked the interrupts from the CPU, but not from the silicon matrix. Upon exiting the critical section, the queued Interrupt Storm crashed the RTOS dispatcher.
  * *Resolution:* Explicitly muted the matrix via `gpio_intr_disable()` prior to the polled benchmark, and re-armed it immediately before the ISR benchmark.

## 4.0 Final Latency Benchmark Matrix
*Data represents the mean execution time and statistical variance (σ²) across a 10,000-sample pipeline at 240 MHz (1 cycle = ~4.16 ns).*

| Architecture | Mean Cycles | Approx. Time | Variance (σ²) | Jitter Profile |
| :--- | :--- | :--- | :--- | :--- |
| **HAL Wrapper** | 55.00 | 229 ns | 0.00 | Zero (Shielded) |
| **Raw Register** | 6.00 | 25 ns | 0.00 | Zero (Shielded) |
| **ISR Context** | 410.12 | 1.70 μs | 10.08 | RTOS State Fluctuation |

## 5.0 Architectural Imperative (Edge AI Trade-Offs)
The data extracted from the silicon dictates strict architectural rules for downstream embedded ML pipelines:

1. **The Abstraction Tax:** The standard Espressif HAL is over **9x slower** than physical hardware limits. Bypassing the HAL and writing directly to the `0x3FF44004` atomic register reclaims ~49 cycles per ingestion event.
2. **The Context Switch Tax:** Executing an asynchronous hardware interrupt costs **~410 cycles**. This accounts for the CPU flushing its instruction pipeline, pushing working registers to RAM, the dispatcher locating the vector, and the final jump to the IRAM handler.
3. **The Compute Starvation Limit:** For rare, aperiodic events (e.g., safety limit switches), the 410-cycle ISR tax is highly efficient. However, for continuous high-frequency ingestion (e.g., an 8 kHz MPU6050 vibration sensor), an ISR-driven pipeline burns **>3.2 Million CPU cycles per second** purely on context switching.
4. **Conclusion:** For real-time Edge AI ingestion, standard Polling and ISRs must be abandoned. The architecture must utilize **Direct Memory Access (DMA)**, allowing the I2S/SPI peripheral to write continuous sensor data directly to RAM while the Xtensa core sleeps, waking only when a complete tensor is ready for inference.
