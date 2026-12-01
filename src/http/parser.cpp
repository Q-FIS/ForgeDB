#include "forge/http.hpp"
#include <cctype>
#include <utility>
#include <limits>

namespace forge::http{
    namespace{

        // Case-insensitive ASCII comparison (header names are case-insensitive).
        bool ascii_iequals(std::string_view a,std::string_view b){
            if(a.size()!=b.size())
                return false;
            else{
                for(std::size_t i=0;i < a.size();i++){
                    // Cast to unsigned char first: tolower() on a negative char is undefined behaviour.
                    unsigned char c = std::tolower(static_cast<unsigned char>(a[i]));
                    unsigned char d = std::tolower(static_cast<unsigned char>(b[i]));
                    if(c!=d)
                        return false;
                }
                return true;
            }
        }

        // Characters allowed in a header name (RFC 9110 "token"). A space or colon is not one.
        bool is_tchar(char c){
            if(std::isalnum(static_cast<unsigned char>(c)))
                return true;
            return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
        }
    }

    std::string_view Request::path() const{
            
            std::string_view sv(target);
            std::size_t q = sv.find('?');
            
            if(q == std::string_view::npos)
                return sv;
            return sv.substr(0,q);
    }           

    std::string_view Request::query() const{
        std::string_view sv(target);
        std::size_t q=sv.find('?');
        if(q == std::string_view::npos)
            return "";
        else
            return sv.substr(q+1);    
    }
    
    std::string_view Request::header(std::string_view name) const {
        for(const auto& h : headers){
            if(ascii_iequals(h.name,name))
                return h.value;
        } 
        return ""; 
    }
    
    bool Request::keep_alive() const { 
        
        std::string_view conn = Request::header("Connection");

        if(version == "HTTP/1.1")
            return !ascii_iequals(conn,"close");
        else if(version == "HTTP/1.0")
            return ascii_iequals(conn,"keep-alive");
        else
            return false;
    }
    
    // Parses ONE request from the start of `input`. Never touches a socket.
    ParseResult parse_request(std::string_view input,const Limits& limits) { 
        
        // 1. Find the end of the headers.
        std::size_t header_end = input.find("\r\n\r\n");
            
        // Not here yet: refuse early if over the limit, otherwise ask for more bytes.
        if(header_end == std::string_view::npos ){
            if(input.size() > limits.max_header_bytes )
                return {ParseStatus::error, 0, {}, 431, "request headers too large"};
            return {ParseStatus::need_more, 0, {}, 0, ""};    
        }
            
        // The "< 4" check stops max_header_bytes-4 from wrapping around (size_t is unsigned).
        if(limits.max_header_bytes < 4 || header_end > limits.max_header_bytes-4 )
            return {ParseStatus::error, 0, {}, 431, "request headers too large"};
            
        // From here on we only look inside head, so we never read past the headers.
        std::string_view head = input.substr(0,header_end);
        std::size_t line_end = head.find("\r\n");
        std::string_view req_line = (line_end == std::string_view::npos) ? head : head.substr(0,line_end);

        // 2. Request line: METHOD SP TARGET SP VERSION.
        std::size_t sp1 = req_line.find(' ');
        
        
        if(sp1 == std::string_view::npos || sp1 == 0)
            return {ParseStatus::error, 0, {}, 400, "bad request line"};
        
        std::string_view method = req_line.substr(0,sp1);
        
        for(char c : method){
            if(c < 'A' || c > 'Z')
                return {ParseStatus::error, 0, {}, 400, "bad method"};
        }
        
        std::size_t sp2 = req_line.find(' ',sp1+1);
        
        if(sp2 == std::string_view::npos)
            return {ParseStatus::error, 0, {}, 400, "bad request line"};
        
        std::string_view target = req_line.substr(sp1 + 1,sp2 - (sp1 + 1));
        std::string_view version = req_line.substr(sp2 + 1);

        if(target.empty() || target[0] != '/')
            return {ParseStatus::error, 0, {}, 400, "bad target"};
        
        if(version != "HTTP/1.1" && version != "HTTP/1.0")
            return {ParseStatus::error, 0, {}, 400, "bad HTTP version"};
        
        Request req;
        req.method = std::string(method);
        req.target = std::string(target);
        req.version = std::string(version);

        // 3. Header lines.
        if(line_end != std::string_view::npos){
            std::size_t pos = line_end + 2;
            
            while(pos <= head.size()){
                std::size_t next = head.find("\r\n", pos);
                std::string_view line = (next == std::string_view::npos) ? head.substr(pos) : head.substr(pos, next-pos);
                std::size_t colon = line.find(':');

                if(colon == std::string_view::npos || colon == 0)
                    return {ParseStatus::error, 0, {}, 400, "bad header line"}; 

                // Token characters only: this also rejects "Host : x" and folded lines (leading space/tab).
                std::string_view name = line.substr(0,colon);
                for(char c : name){
                    if(!is_tchar(c))
                        return {ParseStatus::error, 0, {}, 400, "bad header name"};
                }

                // Chunked bodies are not supported -> 501 (HTTP-4 behaviour).
                if(ascii_iequals(name,"Transfer-Encoding"))
                    return {ParseStatus::error, 0, {}, 501, "Transfer-Encoding is not supported"};

                std::string_view val = line.substr(colon + 1);
                
                while(!val.empty() && (val.front() == ' ' || val.front() == '\t'))
                    val.remove_prefix(1);
                
                while(!val.empty() && (val.back() == ' ' || val.back() == '\t'))
                    val.remove_suffix(1);

                req.headers.push_back(Header{std::string(name), std::string(val)});

                if(next == std::string_view::npos)
                    break;
                else
                    pos = next + 2;
            }
        }

        // 4. Content-Length. No header = no body.
        bool has_content_length = false;
        std::size_t content_length = 0;

        for(const auto& h : req.headers){
           
            // Check EVERY Content-Length header: conflicting values are a request-smuggling risk.
            if(!ascii_iequals(h.name, "Content-Length"))
                continue;
            
            if(h.value.empty())
                return {ParseStatus::error, 0, {}, 400, "Content-Length is empty"};
                
            std::size_t parsed = 0;

            // Digits only, because std::stoul would accept "-5" or "5abc".
            for(char c : h.value){
                if( c < '0' || c > '9')
                    return {ParseStatus::error, 0, {}, 400, "Content-Length is not a number"};
                
                std::size_t digit = static_cast<std::size_t>(c - '0');
                
                // Overflow guard: same as parsed*10 + digit <= max, but the check itself cannot overflow.
                if(parsed > (std::numeric_limits<std::size_t>::max() - digit)/10)
                    return {ParseStatus::error, 0, {}, 400, "Content-Length is too large"};
                parsed = parsed * 10 + digit; 

            }
            
            if(has_content_length && parsed != content_length)
                return {ParseStatus::error, 0, {}, 400, "conflicting Content-Length headers"};
                
            has_content_length = true;
            content_length = parsed;

        }

        // Refuse an over-large body now, before it arrives (HTTP-4 behaviour).
        if(content_length > limits.max_body_bytes)
            return {ParseStatus::error, 0, {}, 413, "request body too large"};

        // 5. Body. body_start <= input.size() here, so the subtraction below cannot wrap around.
        std::size_t body_start = header_end + 4;
        if(input.size() - body_start < content_length)
            return {ParseStatus::need_more, 0, {}, 0, ""};

        req.body = std::string(input.substr(body_start, content_length));
        // consumed = header bytes + 4 (blank line) + body length; the rest is the next request.
        return {ParseStatus::complete, body_start + content_length, std::move(req), 0, ""};
    }
    
}
