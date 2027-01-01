#ifndef ARAVISCAMERA_H
#define ARAVISCAMERA_H
#include "camera_msgs.pb.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

typedef struct _ArvCamera ArvCamera;

// A GenICam camera through Aravis. Errors are thrown as std::runtime_error. Not thread safe: use it from one thread
// at a time (AravisCapture only uses it under the camera's lock).
class AravisCamera
{
public:
    explicit AravisCamera( const std::string& a_device );
    ~AravisCamera();
    AravisCamera( const AravisCamera& ) = delete;
    AravisCamera& operator=( const AravisCamera& ) = delete;

    void setBool( const std::string& a_feature, bool a_value );
    bool getBool( const std::string& a_feature );
    void setFloat( const std::string& a_feature, double a_value );
    double getFloat( const std::string& a_feature );
    void setEnum( const std::string& a_feature, const std::string& a_value );
    std::string getEnum( const std::string& a_feature );
    void setInt( const std::string& a_feature, int64_t a_value );
    int64_t getInt( const std::string& a_feature );
    void executeCommand( const std::string& a_feature );
    // Starting also reads the binning, which cannot change while acquiring.
    void startAcquisition();
    void stopAcquisition();
    // The binning of the acquisition (2: 2x2), or 0 when the camera has none or it is not known.
    int binning() const
    {
        return m_binning;
    }

    std::string vendor();
    std::string model();
    std::string serialNumber();
    // Bytes of one frame in the current settings.
    std::size_t payload();
    // The largest image: sensor size, or the largest width and height.
    void maxSize( int& a_width, int& a_height );
    ArvCamera* handle() const
    {
        return m_camera;
    }

    // All GenICam features the user can see (GenICam's Root category, recursively), with their values, as generic
    // features; a_volatileOnly: only read-only numbers (temperatures, counters, ...). a_filter can hide features
    // (true: keep) and change them (e.g. remove enumeration entries).
    void addFeatures( camera_msgs::Features& a_out, bool a_volatileOnly,
                      const std::function< bool( camera_msgs::Feature& ) >& a_filter );
    // Sets a feature from the message (or executes a command).
    void setFeature( const camera_msgs::SetFeature& a_msg );
    // Whether GenICam reports the feature as locked (e.g. size and pixel format during acquisition).
    bool isLocked( const std::string& a_feature );
    // Whether the feature is a command (executed, not set to a value).
    bool isCommand( const std::string& a_feature );
    // a_lost is called when Aravis loses the camera (unplugged, or not answering): once, from one of Aravis'
    // threads, so it should only take note. Replaces an earlier callback; none after the camera is destroyed.
    void onControlLost( std::function< void() > a_lost );
    // USB3 Vision, Aravis 0.8 only: switches off the camera's stream interface. Aravis 0.8 cancels its USB transfers
    // before it does that when a stream is destroyed, which can leave part of a frame in the camera; its asynchronous
    // stream then never finds the start of a frame again (only incomplete frames until the camera is reset).
    void disableUsbStream();

    // The device IDs Aravis finds.
    static std::vector< std::string > getList();

private:
    static void controlLost( void* a_device, void* a_self );

    ArvCamera* m_camera{ nullptr };
    int m_binning = 0;
    std::function< void() > m_lost;
    unsigned long m_lostHandler = 0;
};

#endif // ARAVISCAMERA_H
