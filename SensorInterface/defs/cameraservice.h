#ifndef CAMERASERVICE_H
#define CAMERASERVICE_H
#include "camera_msgs.pb.h"
#include <featurecamera.h>
#include <mutex>
#include <sepia/comm2/observer.h>
#include <string>
#include <vector>

// Answers camera_msgs.proto for the cameras of one capture (one interface), so any client can show and change
// their settings without knowing the kind of camera. Runs on the thread of the Receiver it is added to.
class CameraService : public sepia::comm2::Observer< camera_msgs::RequestCameraList >,
                      public sepia::comm2::Observer< camera_msgs::RequestFeatures >,
                      public sepia::comm2::Observer< camera_msgs::SetFeature >,
                      public sepia::comm2::Observer< camera_msgs::SetFeatures >
{
public:
    // a_interface: "ASI", "ARAVIS", ...; the cameras must outlive the service.
    CameraService( const std::string& a_interface, std::vector< FeatureCamera* > a_cameras );
    ~CameraService() override;
    CameraService( const CameraService& ) = delete;
    CameraService& operator=( const CameraService& ) = delete;

protected:
    void receive( const camera_msgs::RequestCameraList& a_msg ) override;
    void receive( const camera_msgs::RequestFeatures& a_msg ) override;
    void receive( const camera_msgs::SetFeature& a_msg ) override;
    void receive( const camera_msgs::SetFeatures& a_msg ) override;

private:
    // The camera of a key, or nullptr.
    FeatureCamera* find( const std::string& a_camera ) const;
    // Sends the complete features of the camera, as the answer to a request (from any thread).
    void sendFeatures( FeatureCamera* a_camera, const std::string& a_key, uint32_t a_requestId, const std::string& a_error );

    std::string m_interface;
    std::vector< FeatureCamera* > m_cameras;
};

#endif // CAMERASERVICE_H
