#ifndef V4L2CAPTURE_H
#define V4L2CAPTURE_H
#include <atomic>
#include <featurecamera.h>
#include <memory>
#include <sensorinterface.h>
#include <vector>

// V4L2 video capture devices (UVC webcams, capture cards). Opens the first a_cameras of them (all with 0) and
// writes each one's frames to its own stream, "V4L2_0", "V4L2_1", ...: Motion-JPEG and YUV decoded to RGB24, grey,
// 16-bit grey, Bayer and RGB as they come. The pixel format, frame size and frame rate, and the device's own
// controls, can be read and set through camera_msgs.proto (see CameraService), as for the other interfaces.
class V4L2Capture : public SensorInterface
{
public:
    explicit V4L2Capture( int a_cameras );
    ~V4L2Capture() override;
    void stop() override;
    void join() override;
    void start() override;
    bool isTerminated() override;
    std::vector< FeatureCamera* > featureCameras() override;

private:
    class Camera;

    int m_cameraCount;
    std::vector< std::unique_ptr< Camera > > m_cameras;
    std::atomic_bool m_terminate{ false };
};

#endif // V4L2CAPTURE_H
