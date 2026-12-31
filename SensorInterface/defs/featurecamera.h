#ifndef FEATURECAMERA_H
#define FEATURECAMERA_H
#include "camera_msgs.pb.h"
#include <functional>
#include <memory>
#include <mutex>
#include <string>

// A camera whose settings are described generically, as camera_msgs.proto's features. Each capture that supports
// it (ASI, Aravis) gives its cameras to the CameraService, which answers the messages for them.
class FeatureCamera
{
public:
    virtual ~FeatureCamera() = default;

    // Name, model, serial number, stream and image index; the service fills in the camera key and the interface.
    virtual camera_msgs::CameraEntry entry() const = 0;
    // Adds the features with their values: all, or only those that change by themselves.
    virtual void features( camera_msgs::Features& a_out, bool a_volatileOnly ) = 0;

    // Called with an empty string or the error, when the change is done: at once, or later on another thread.
    using Done = std::function< void( const std::string& a_error ) >;
    virtual void set( const camera_msgs::SetFeature& a_msg, Done a_done ) = 0;
    // Sets all of a_msg's features as one change (see camera_msgs.proto's SetFeatures); a_done as for set().
    virtual void setAll( const camera_msgs::SetFeatures& a_msg, Done a_done ) = 0;

    // Called by changed(): the service sends the features to every client. Empty to stop; waits for a call that runs.
    void setChanged( std::function< void() > a_changed )
    {
        std::lock_guard< std::mutex > lock( m_changedMutex );
        m_changed = std::move( a_changed );
    }

protected:
    // The features changed by themselves (an exposure ended, video stopped on an error): from any thread.
    void changed()
    {
        std::lock_guard< std::mutex > lock( m_changedMutex );
        if( m_changed )
        {
            m_changed();
        }
    }

    // Sets a_msg's features one by one with set(), in order; a_done once all are done, with the first error.
    void setEach( const camera_msgs::SetFeatures& a_msg, Done a_done )
    {
        struct State
        {
            std::mutex m_mutex;
            int m_left = 0;
            std::string m_error;
            Done m_done;
        };

        auto state = std::make_shared< State >();
        state->m_left = a_msg.features_size();
        state->m_done = std::move( a_done );
        if( state->m_left == 0 )
        {
            state->m_done( "" );
            return;
        }

        for( const camera_msgs::SetFeature& feature : a_msg.features() )
        {
            set( feature, [ state, name = feature.name() ]( const std::string& a_error )
            {
                std::unique_lock< std::mutex > lock( state->m_mutex );
                if( !a_error.empty() && state->m_error.empty() )
                {
                    state->m_error = name + ": " + a_error;
                }

                if( --state->m_left == 0 )
                {
                    const std::string error = state->m_error;
                    lock.unlock();
                    state->m_done( error );
                }
            } );
        }
    }

private:
    std::mutex m_changedMutex;
    std::function< void() > m_changed;
};

#endif // FEATURECAMERA_H
