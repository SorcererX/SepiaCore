#ifndef ASICAPTURE_H
#define ASICAPTURE_H
#include <ASICamera2.h>
#include <featurecamera.h>
#include <sensorinterface.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sepia
{
    class Writer;
}

// ZWO ASI cameras through ZWO's SDK (libASICamera2). Opens every connected camera, writes each camera's frames to
// its own SepiaStream ("ASI_<camera id>") and is controlled with camera_msgs.proto's generic features, which carry
// all of ZWO's API (the SharpCap bridge, AsiClient, uses them too).
class AsiCapture : public SensorInterface
{
public:
    AsiCapture();
    ~AsiCapture() override;
    void start() override;
    void stop() override;
    void join() override;
    bool isTerminated() override;
    std::size_t getCameraCount() const;
    std::vector< FeatureCamera* > featureCameras() override;

    AsiCapture( const AsiCapture& ) = delete;
    AsiCapture& operator=( const AsiCapture& ) = delete;

private:
    struct Camera;
    class Generic;

    // An image format as ZWO's SDK sets it: size, offsets and binning in binned pixels.
    struct Format
    {
        int m_width = 0;
        int m_height = 0;
        int m_bin = 1;
        int m_imageType = 0;
        int m_startX = 0;
        int m_startY = 0;
    };

    // Runs a_command on the camera's thread, between frames.
    void queue( Camera* a_camera, std::function< void() > a_command );
    void cameraThread( Camera* a_camera );

    // On the camera's thread:
    // Return ZWO's error code.
    int setFormat( Camera* a_camera, const Format& a_format );
    int startVideo( Camera* a_camera );
    int stopVideo( Camera* a_camera );
    int startExposure( Camera* a_camera, bool a_isDark );
    // Copies the camera thread's state for other threads (Generic).
    void share( Camera* a_camera );
    // share(), then the features go to every client (a change nobody asked for).
    void report( Camera* a_camera );
    void readVideoFrame( Camera* a_camera );
    void checkExposure( Camera* a_camera );
    void publishFrame( Camera* a_camera );
    void readFormat( Camera* a_camera );

    std::vector< std::unique_ptr< Camera > > m_cameras;
    std::atomic_bool m_terminate{ false };
};

#endif // ASICAPTURE_H
