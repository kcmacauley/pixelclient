#include "Animation.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
//#include "esp_log.h"

#include "Hub75Display.h"
#include "Config.h"

//const char TAG[] = "Anim";

struct QueueEntry {
    Image* image;
    TaskHandle_t callingTask;
};

static QueueHandle_t imageQueue;
static SemaphoreHandle_t animationMutex;
static const uint8_t blackFrame[64 * 32 * 4] = {};

static void
animationTask(void*)
{
    hub75DisplaySetup();
    // The display mutex and DMA buffers are created by hub75DisplaySetup().
    // Apply persisted settings only after setup has completed; app_main() can
    // otherwise race this task during boot and call into an uninitialized
    // display driver.
    hub75DisplaySetBrightness(Config::instance().brightness());
    hub75DisplaySetEnabled(Config::instance().displayEnabled());
    
    std::unique_ptr<Image> image;
    auto delay = portMAX_DELAY;
    while (true) {
        QueueEntry next{};
        bool qr = xQueueReceive(imageQueue, &next, delay);
        if (qr) {
            image.reset(next.image);
            if (!image) {
                hub75DisplayDraw(blackFrame);
            }
            // Tell the calling task we've released the old buffer
            xTaskNotifyGive(next.callingTask);
        }
        if (image) {
            uint32_t nextFrame = image->render(&hub75DisplayDraw);
            if (nextFrame == Image::ANIMATION_END) {
                delay = portMAX_DELAY;
                image.reset();
            } else {
                delay = nextFrame / portTICK_PERIOD_MS;
            }
        }
    }
}

void animationSetup()
{
    imageQueue = xQueueCreate(1, sizeof(QueueEntry));
    animationMutex = xSemaphoreCreateMutex();
    assert(imageQueue && animationMutex);
    xTaskCreate(animationTask, "animationTask", 4096, nullptr, 10, nullptr);
}

void animationStart(std::unique_ptr<Image>&& image)
{
    xSemaphoreTake(animationMutex, portMAX_DELAY);
    // Setup so the animation thread can send a direct to task notification 
    // back to us once it's released any buffers from the previously running
    // animation. This way we can try to maximize the amount of free RAM for
    // the incoming animation before allocating it.
    QueueEntry e{ image.get(), xTaskGetCurrentTaskHandle() };
    xTaskNotifyStateClear(e.callingTask);
    if (xQueueSendToBack(imageQueue, &e, 0)) {
        // Successfully enqueued the work item so the animation thread will
        // take ownership of the passed Image, so release our ownership of it
        // and block until we get the signal from the Animation thread
        // any previous buffers are freed.
        image.release();
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    xSemaphoreGive(animationMutex);
}
