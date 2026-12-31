#ifndef ARAVISCAPTURE_H
#define ARAVISCAPTURE_H
#include <atomic>
#include <condition_variable>
#include <featurecamera.h>
#include <memory>
#include <mutex>
#include <sensorinterface.h>
#include <string>
#include <thread>
#include <vector>

namespace sepia
{
    class Writer;
}

// GenICam cameras (GigE Vision, USB3 Vision) through Aravis. Opens the first a_cameras cameras Aravis finds and
// writes their frames to the stream "ARAVIS", one image per camera; a frame is published when every acquiring
// camera has delivered an image (or after a second, so one stalled camera does not stop the others). The pixel
// format, size and timestamps are in each image's header. All GenICam features can be read and set through
// camera_msgs.proto (see CameraService).
class AravisCapture : public SensorInterface
{
public:
    explicit AravisCapture( std::size_t a_cameras );
    ~AravisCapture() override;
    void stop() override;
    void join() override;
    void start() override;
    bool isTerminated() override;
    std::vector< FeatureCamera* > featureCameras() override;

private:
    class Camera;
    void cameraThread( Camera* a_camera );
    // Copies the image into the camera's slot of the frame being written, and publishes the frame when complete.
    void deliver( Camera* a_camera, struct _ArvBuffer* a_buffer );
    void publishLocked();
    // Whether every acquiring camera has delivered its image to the frame being written (and one has).
    bool completeLocked() const;
    // Publishes the frame if no acquiring camera's image is missing (after a camera stopped).
    void publishIfComplete();

    std::size_t m_cameraCount{ 0 };
    std::vector< std::unique_ptr< Camera > > m_cameras;
    std::unique_ptr< sepia::Writer > m_writer;
    std::atomic_bool m_terminate{ false };

    // The frame being written: which cameras have delivered their image to it.
    std::mutex m_publishMutex;
    std::condition_variable m_published;
    std::vector< bool > m_delivered;
    uint32_t m_frameNumber{ 0 };
};

#endif // ARAVISCAPTURE_H
